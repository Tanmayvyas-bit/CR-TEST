#pragma once

// Deliberately depends only on the C library, not on Arduino.h, so the
// measurement and validation logic can be compiled and tested on a host.
// See firmware/test/.
#include <stdint.h>
#include <math.h>

// =====================================================================
//  Measurement types and validation
// =====================================================================

enum Channel : uint8_t
{
  CH_R = 0,
  CH_Y = 1,
  CH_B = 2,
  CH_N = 3,
  CH_COUNT = 4
};

inline const char *channelName(uint8_t ch)
{
  switch (ch)
  {
  case CH_R: return "R";
  case CH_Y: return "Y";
  case CH_B: return "B";
  case CH_N: return "N";
  default:   return "?";
  }
}

// One PZEM channel, already scaled to primary-side engineering units.
struct ChannelReading
{
  float voltage;   // V
  float current;   // A, primary side
  float power;     // W, primary side
  float energy;    // kWh, primary side, cumulative since meter reset
  float frequency; // Hz
  float pf;        // 0..1, unsigned
  bool valid;      // false if the Modbus read failed or values implausible
};

// A coherent snapshot of all four channels. Taken as a tight burst so the
// four currents are comparable, which matters because the neutral check
// below compares them against each other.
struct TransformerSample
{
  uint32_t uptime_s;
  uint32_t epoch_s; // 0 if the modem has not supplied network time yet
  ChannelReading ch[CH_COUNT];
  bool complete; // true only if all four channels read cleanly
};

// ---------------------------------------------------------------------
//  Plausibility bounds for an Indian LT distribution feeder.
//
//  These are deliberately wide. They exist to reject nonsense, not to
//  enforce power quality. Validating the captured 71,478-row dataset
//  against these limits rejected 5 rows: four with impossible voltages
//  and one that reported a neutral current of 86,815,720 A. A controller
//  that acts on a reading like that will operate contactors for no
//  reason, so the gate belongs here, on the device, before the value is
//  ever uploaded.
// ---------------------------------------------------------------------
static const float LIMIT_V_MIN = 80.0f;  // PZEM itself cannot measure below 80 V
static const float LIMIT_V_MAX = 300.0f;
static const float LIMIT_I_MAX = 2000.0f;
static const float LIMIT_F_MIN = 45.0f;
static const float LIMIT_F_MAX = 55.0f;

inline float sanitise(float v)
{
  return isnan(v) || isinf(v) ? 0.0f : v;
}

// Validate a live phase channel. The neutral channel is checked separately
// because it has no meaningful voltage of its own.
inline bool phaseChannelPlausible(const ChannelReading &r)
{
  if (r.voltage < LIMIT_V_MIN || r.voltage > LIMIT_V_MAX) return false;
  if (r.current < 0.0f || r.current > LIMIT_I_MAX) return false;
  if (r.frequency < LIMIT_F_MIN || r.frequency > LIMIT_F_MAX) return false;
  if (r.pf < 0.0f || r.pf > 1.0f) return false;
  return true;
}

inline bool neutralChannelPlausible(const ChannelReading &r)
{
  return r.current >= 0.0f && r.current <= LIMIT_I_MAX;
}

// ---------------------------------------------------------------------
//  Expected neutral current
//
//  For a 3-phase 4-wire system with roughly equal power factor across
//  phases and 120 degrees of separation, the neutral carries the phasor
//  sum of the three phase currents:
//
//      I_N = sqrt(Ir^2 + Iy^2 + Ib^2 - Ir*Iy - Iy*Ib - Ib*Ir)
//
//  which is equivalent to 2.121 * (population sigma of the three phase
//  currents). Minimising neutral current and equalising the three phase
//  currents are therefore the same objective.
//
//  Checked against the captured dataset this predicts the measured
//  neutral to a mean absolute error of 3.65 A with a +1.98 A bias, on a
//  feeder whose neutral averaged 31.8 A.
//
//  On the device this is used only as a sanity check on the CT and meter
//  chain, not as a substitute for the measurement. A large sustained
//  divergence between measured and expected neutral means a CT is
//  reversed, open, wired to the wrong channel, or scaled with the wrong
//  ratio.
// ---------------------------------------------------------------------
inline float expectedNeutralCurrent(float ir, float iy, float ib)
{
  float q = ir * ir + iy * iy + ib * ib;
  float cross = ir * iy + iy * ib + ib * ir;
  float d = q - cross;
  return d <= 0.0f ? 0.0f : sqrtf(d);
}

inline float sampleExpectedNeutral(const TransformerSample &s)
{
  return expectedNeutralCurrent(s.ch[CH_R].current,
                                s.ch[CH_Y].current,
                                s.ch[CH_B].current);
}

// Absolute divergence between what the neutral CT reports and what the
// three phase currents imply. Uploaded as a diagnostic so the server can
// spot a miswired unit without a site visit.
inline float neutralDivergence(const TransformerSample &s)
{
  return fabsf(s.ch[CH_N].current - sampleExpectedNeutral(s));
}
