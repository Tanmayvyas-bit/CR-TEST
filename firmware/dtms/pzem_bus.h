#pragma once

#include <PZEM004Tv30.h>
#include "config.h"
#include "calibration.h"
#include "measurement.h"

// =====================================================================
//  Four PZEM-004T meters on one addressed Modbus-RTU bus
//
//  Wiring: every meter's TX and RX tie to the same pair of ESP32 pins.
//  Only the addressed meter answers a request, so the bus works, but note
//  that the PZEM drives its TX line actively rather than open-drain. With
//  four transmitters on one net a 1k series resistor at each meter's TX
//  pin is cheap insurance against contention during a malformed frame.
//
//  Addresses are programmed once per meter, with a single meter connected
//  at a time, using the console "addr" command.
// =====================================================================

static HardwareSerial PzemSerial(PZEM_UART_NUM);

static PZEM004Tv30 *g_meters[CH_COUNT];
static uint16_t g_readFailures[CH_COUNT];
static uint32_t g_readTotal[CH_COUNT];

inline void pzemBusBegin()
{
  PzemSerial.begin(PZEM_BAUD, SERIAL_8N1, PZEM_RX_PIN, PZEM_TX_PIN);

  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    g_meters[i] = new PZEM004Tv30(PzemSerial, PZEM_RX_PIN, PZEM_TX_PIN,
                                  g_cal.ch[i].modbus_addr);
    g_readFailures[i] = 0;
    g_readTotal[i] = 0;
  }
}

// ---------------------------------------------------------------------
//  Read one channel.
//
//  The previous firmware did this:
//
//      d.voltage = meter.voltage();
//      if (isnan(d.voltage) || d.voltage <= 0) {
//          d.voltage = d.current = ... = 0;   // discards current
//          return;
//      }
//
//  That conflates two different conditions and breaks the neutral
//  channel. The neutral PZEM has no voltage of its own; its voltage
//  terminals are wired across a phase purely so the meter can power up
//  and talk. If that reference phase sags, browns out, or is simply not
//  fitted, the old code threw away the neutral current reading. The one
//  measurement the optimisation engine cannot work without would read a
//  clean, plausible-looking zero.
//
//  A failed Modbus read and a genuine zero are distinguishable: the
//  library returns NAN when a transaction fails and a real number when it
//  succeeds. Gate validity on NAN, not on the magnitude of the voltage.
// ---------------------------------------------------------------------
inline void pzemRead(uint8_t chIdx, ChannelReading &out)
{
  PZEM004Tv30 &m = *g_meters[chIdx];
  const ChannelCal &cal = g_cal.ch[chIdx];
  const float scale = channelScale(cal);
  const bool isNeutral = (chIdx == CH_N);

  g_readTotal[chIdx]++;

  // One getter triggers one Modbus transaction for all ten registers; the
  // library serves the rest from a 200 ms cache. Read voltage first and use
  // it as the liveness probe for the transaction as a whole.
  float v = m.voltage();

  if (isnan(v))
  {
    out = ChannelReading{0, 0, 0, 0, 0, 0, false};
    g_readFailures[chIdx]++;
    return;
  }

  float i = m.current();
  float p = m.power();
  float e = m.energy();
  float f = m.frequency();
  float pf = m.pf();

  // A valid transaction with NAN in a single field means that field is
  // unavailable, not that the meter is gone. Treat it as zero.
  out.voltage = sanitise(v);
  out.current = sanitise(i) * scale;
  out.frequency = sanitise(f);
  out.pf = sanitise(pf);

  if (isNeutral)
  {
    // Power, energy and power factor are meaningless on the neutral
    // channel: they would be computed from a phase voltage against the
    // neutral current. Report zero rather than a plausible-looking lie.
    out.power = 0.0f;
    out.energy = 0.0f;
    out.pf = 0.0f;
    out.valid = neutralChannelPlausible(out);
  }
  else
  {
    out.power = sanitise(p) * scale;
    float energy_kwh = sanitise(e) * scale - cal.energy_offset_kwh;
    out.energy = energy_kwh < 0.0f ? 0.0f : energy_kwh;
    out.valid = phaseChannelPlausible(out);
  }
}

// Read all four channels back to back so the currents in one sample are
// taken within a few hundred milliseconds of each other. The neutral
// consistency check in measurement.h compares these currents against each
// other, so a loosely spaced sweep would produce false divergence alarms
// during a load step.
inline void pzemReadAll(TransformerSample &s)
{
  s.uptime_s = millis() / 1000;
  s.epoch_s = 0;
  s.complete = true;

  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    pzemRead(i, s.ch[i]);
    if (!s.ch[i].valid) s.complete = false;
  }
}

inline bool pzemSetAddress(uint8_t newAddr)
{
  // Broadcast-style write: with exactly one meter on the bus, an
  // unaddressed instance will reach it whatever its current address.
  PZEM004Tv30 any(PzemSerial, PZEM_RX_PIN, PZEM_TX_PIN);
  return any.setAddress(newAddr);
}

inline bool pzemResetEnergy(uint8_t chIdx)
{
  if (chIdx >= CH_COUNT) return false;
  return g_meters[chIdx]->resetEnergy();
}

inline float pzemFailureRate(uint8_t chIdx)
{
  if (chIdx >= CH_COUNT || g_readTotal[chIdx] == 0) return 0.0f;
  return (float)g_readFailures[chIdx] / (float)g_readTotal[chIdx];
}
