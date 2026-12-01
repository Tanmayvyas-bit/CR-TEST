#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include "config.h"
#include "measurement.h"
#include "ct_scale.h"

// =====================================================================
//  Per-channel CT calibration, persisted in NVS
//
//  The previous firmware hard-coded a single ratio for every channel:
//
//      #define CT_RATIO 40.0f      // include/data_types.h
//
//  That is wrong for this build in two ways. First, 40 corresponds to a
//  200/5 CT, not the 500/5 CTs now being fitted (ratio 100). Second, the
//  neutral channel wants a different CT from the phases, so one global
//  constant cannot describe the unit. Changing a CT in the field should
//  also not require a reflash.
//
//  Scaling actually applied to a PZEM current reading:
//
//      primary_A = pzem_A * (ct_primary / ct_secondary) / turns * gain
//
//  turns is the number of times the CT secondary conductor passes through
//  the PZEM's split-core clamp. See the headroom notes below: on a 500/5
//  CT this is the difference between a usable neutral measurement and a
//  worthless one.
// =====================================================================

// ChannelCal, channelScale() and the headroom helpers live in ct_scale.h
// so they can be host tested. See firmware/test/.

struct Calibration
{
  ChannelCal ch[CH_COUNT];
  char apn[40];
  uint32_t upload_interval_ms;
};

static Calibration g_cal;
static Preferences g_prefs;

// ---------------------------------------------------------------------
//  Measurement headroom
//
//  How much of the PZEM's 0-100 A range a given primary current actually
//  uses. A 500/5 CT with a single pass through the clamp maps the full
//  500 A primary onto just 5 A at the meter, so the whole working range
//  of the transformer is squeezed into the bottom 5% of the sensor.
//
//  That is survivable on the phases and damaging on the neutral. The
//  captured dataset has a neutral current averaging 31.8 A and peaking at
//  72.3 A. Through a 500/5 CT at one turn that is 0.32 A at the meter:
//  0.3% of full scale, and only 16 counts above the 0.02 A threshold
//  below which the PZEM reports nothing at all. Neutral current is the
//  quantity this entire system exists to minimise, so it is the one
//  channel that cannot be measured at the bottom of the scale.
//
//  Passing the secondary through the clamp N times multiplies what the
//  meter sees by N. Ten turns on a 500/5 CT puts 500 A primary at 50 A on
//  the meter, half of full scale, with the primary-side resolution
//  improving from 0.1 A to 0.01 A.
//
//  The arithmetic is in ct_scale.h and covered by host tests.
// ---------------------------------------------------------------------

inline void calDefaults()
{
  static const uint8_t addrs[CH_COUNT] = {
      PZEM_ADDR_R, PZEM_ADDR_Y, PZEM_ADDR_B, PZEM_ADDR_N};

  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    g_cal.ch[i].modbus_addr = addrs[i];
    g_cal.ch[i].ct_primary = 500.0f;
    g_cal.ch[i].ct_secondary = 5.0f;
    g_cal.ch[i].turns = 1.0f;
    g_cal.ch[i].gain = 1.0f;
    g_cal.ch[i].energy_offset_kwh = 0.0f;
  }

  strncpy(g_cal.apn, "airtelgprs.com", sizeof(g_cal.apn) - 1);
  g_cal.apn[sizeof(g_cal.apn) - 1] = '\0';
  g_cal.upload_interval_ms = UPLOAD_INTERVAL_MS;
}

inline void calSave()
{
  g_prefs.begin("dtms", false);
  g_prefs.putBytes("cal", &g_cal, sizeof(g_cal));
  g_prefs.end();
}

inline void calLoad()
{
  calDefaults();

  g_prefs.begin("dtms", true);
  size_t len = g_prefs.getBytesLength("cal");
  if (len == sizeof(g_cal))
    g_prefs.getBytes("cal", &g_cal, sizeof(g_cal));
  g_prefs.end();

  // Guard against a corrupt or part-written blob putting a zero or a NaN
  // into the scale path, which would silently zero every current reading.
  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    ChannelCal &c = g_cal.ch[i];
    if (!(c.ct_primary > 0.0f) || !(c.ct_secondary > 0.0f) ||
        !(c.turns > 0.0f) || !(c.gain > 0.0f))
    {
      c.ct_primary = 500.0f;
      c.ct_secondary = 5.0f;
      c.turns = 1.0f;
      c.gain = 1.0f;
    }
  }
  if (g_cal.upload_interval_ms < 1000) g_cal.upload_interval_ms = UPLOAD_INTERVAL_MS;
}

// Emitted at boot and on the console "cal" command. Flags a CT chain that
// cannot resolve the currents this site is going to see.
inline void calReport()
{
  Serial.println();
  Serial.println(F("---- CT calibration ----"));
  Serial.println(F("ch addr      CT   turns  scale   dead-band  resolution  over-range"));

  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    const ChannelCal &c = g_cal.ch[i];
    Serial.printf(" %s  0x%02X %4.0f/%-2.0f %5.1f %6.2f %9.2f A %9.3f A %9.0f A\n",
                  channelName(i), c.modbus_addr, c.ct_primary, c.ct_secondary,
                  c.turns, channelScale(c), deadBandPrimary(c),
                  resolutionPrimary(c), overRangePrimary(c));
  }

  // The neutral channel is the one worth shouting about.
  const ChannelCal &n = g_cal.ch[CH_N];
  float typical_neutral = 32.0f; // observed mean on the captured feeder
  float at_meter = pzemSideCurrent(n, typical_neutral);
  float pct = 100.0f * at_meter / PZEM_RANGE_A;

  Serial.println();
  Serial.printf("Neutral: %.0f A primary lands at %.3f A on the meter (%.2f%% of range)\n",
                typical_neutral, at_meter, pct);

  if (at_meter < PZEM_START_A * 10.0f)
    Serial.println(F("WARNING  neutral CT chain is below usable resolution. Add turns "
                     "through the clamp or fit a lower-ratio CT on neutral."));
  else if (pct < 2.0f)
    Serial.println(F("CAUTION  neutral is measured in the bottom 2% of the PZEM range. "
                     "Accuracy will be poor. Consider more turns through the clamp."));
  else
    Serial.println(F("Neutral CT chain has usable headroom."));

  Serial.println(F("------------------------"));
}
