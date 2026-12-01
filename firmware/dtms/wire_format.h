#pragma once

// =====================================================================
//  Spool record wire format
//
//  Dependency-free on purpose: this is the one part of the firmware where
//  a quantisation bug silently corrupts data instead of failing loudly,
//  so it is compiled and tested on a host against real feeder readings.
//  See firmware/test/test_wire_format.cpp.
// =====================================================================

#include <stdint.h>
#include <math.h>
#include <string.h>
#include "measurement.h"

// ---------------------------------------------------------------------
//  Compact spool record
//
//  40 bytes, so a 1024-deep ring costs 40 KB of RAM. At the 15 s upload
//  cadence that covers a little over four hours of cellular outage.
//
//  Currents are stored in 0.01 A units, giving a 655.35 A ceiling. That
//  is above the 500 A primary rating of the fitted CTs; a reading past it
//  saturates and sets FLAG_SATURATED rather than wrapping.
// ---------------------------------------------------------------------
struct __attribute__((packed)) SpoolRecord
{
  uint32_t epoch_s;   // UTC seconds, 0 if the clock was never synced
  uint32_t uptime_s;
  uint16_t v_dV[3];   // 0.1 V
  uint16_t i_cA[4];   // 0.01 A, R Y B N
  uint32_t e_cWh[3];  // 0.01 kWh
  uint16_t f_cHz;     // 0.01 Hz
  uint8_t pf_q[3];    // pf * 200
  uint8_t flags;
};

static_assert(sizeof(SpoolRecord) == 40, "SpoolRecord must stay 40 bytes");

static const uint8_t FLAG_CH_R_OK = 1 << 0;
static const uint8_t FLAG_CH_Y_OK = 1 << 1;
static const uint8_t FLAG_CH_B_OK = 1 << 2;
static const uint8_t FLAG_CH_N_OK = 1 << 3;
static const uint8_t FLAG_SATURATED = 1 << 4;
static const uint8_t FLAG_CLOCK_OK = 1 << 5;

// Quantise a positive float onto an unsigned integer field, saturating
// rather than wrapping. Wrapping is the dangerous failure here: a 600 A
// fault current that wrapped to a small number would look like a healthy
// reading to the optimisation engine.
template <typename T>
static inline T quantise(float v, float scale, T maxv, bool &saturated)
{
  if (!(v > 0.0f)) return 0; // also catches NaN
  float s = v * scale;
  if (s > (float)maxv)
  {
    saturated = true;
    return maxv;
  }
  return (T)(s + 0.5f);
}

inline SpoolRecord encodeSample(const TransformerSample &s, uint32_t epoch_s)
{
  SpoolRecord r;
  memset(&r, 0, sizeof(r));
  bool sat = false;

  r.epoch_s = epoch_s;
  r.uptime_s = s.uptime_s;

  for (uint8_t i = 0; i < 3; i++)
  {
    r.v_dV[i] = quantise<uint16_t>(s.ch[i].voltage, 10.0f, 65535, sat);
    r.e_cWh[i] = quantise<uint32_t>(s.ch[i].energy, 100.0f, 0xFFFFFFFFu, sat);
    r.pf_q[i] = quantise<uint8_t>(s.ch[i].pf, 200.0f, 200, sat);
  }
  for (uint8_t i = 0; i < CH_COUNT; i++)
    r.i_cA[i] = quantise<uint16_t>(s.ch[i].current, 100.0f, 65535, sat);

  r.f_cHz = quantise<uint16_t>(s.ch[CH_R].frequency, 100.0f, 65535, sat);

  if (s.ch[CH_R].valid) r.flags |= FLAG_CH_R_OK;
  if (s.ch[CH_Y].valid) r.flags |= FLAG_CH_Y_OK;
  if (s.ch[CH_B].valid) r.flags |= FLAG_CH_B_OK;
  if (s.ch[CH_N].valid) r.flags |= FLAG_CH_N_OK;
  if (sat) r.flags |= FLAG_SATURATED;
  if (epoch_s > 0) r.flags |= FLAG_CLOCK_OK;

  return r;
}

// ---- decode accessors, used by the JSON encoder and by the tests ----
inline float recVoltage(const SpoolRecord &r, uint8_t ph) { return r.v_dV[ph] / 10.0f; }
inline float recCurrent(const SpoolRecord &r, uint8_t ch) { return r.i_cA[ch] / 100.0f; }
inline float recEnergy(const SpoolRecord &r, uint8_t ph) { return r.e_cWh[ph] / 100.0f; }
inline float recPf(const SpoolRecord &r, uint8_t ph) { return r.pf_q[ph] / 200.0f; }
inline float recFrequency(const SpoolRecord &r) { return r.f_cHz / 100.0f; }

// Active power is not spooled. The meter's own reading is V*I*pf to
// within its 0.5% tolerance, so recomputing it keeps the record at 40
// bytes without losing anything the server needs.
inline float recPower(const SpoolRecord &r, uint8_t ph)
{
  return recVoltage(r, ph) * recCurrent(r, ph) * recPf(r, ph);
}

inline float recExpectedNeutral(const SpoolRecord &r)
{
  return expectedNeutralCurrent(recCurrent(r, CH_R), recCurrent(r, CH_Y),
                                recCurrent(r, CH_B));
}
