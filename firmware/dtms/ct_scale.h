#pragma once

// =====================================================================
//  CT chain scaling and measurement headroom
//
//  Dependency-free so it can be host tested. A mistake here is invisible
//  in the field: every reading stays plausible and every reading is
//  wrong by a constant factor.
// =====================================================================

#include <stdint.h>

// ---- PZEM-004T v3.0, 100 A variant: datasheet limits ----
//   range 0-100 A, resolution 0.001 A, starting current 0.02 A, 0.5%
static const float PZEM_RANGE_A = 100.0f;
static const float PZEM_START_A = 0.02f;
static const float PZEM_RESOLUTION_A = 0.001f;

struct ChannelCal
{
  uint8_t modbus_addr;
  float ct_primary;   // CT primary rating, A      (500 for a 500/5)
  float ct_secondary; // CT secondary rating, A    (5 for a 500/5)
  float turns;        // secondary passes through the PZEM clamp
  float gain;         // field trim against a reference meter, nominal 1.0
  float energy_offset_kwh;
};

// primary_A = pzem_A * scale
inline float channelScale(const ChannelCal &c)
{
  if (!(c.ct_secondary > 0.0f) || !(c.turns > 0.0f)) return 1.0f;
  return (c.ct_primary / c.ct_secondary) / c.turns * c.gain;
}

// What a given primary current reads as at the meter terminals.
inline float pzemSideCurrent(const ChannelCal &c, float primary_A)
{
  float s = channelScale(c);
  return s > 0.0f ? primary_A / s : 0.0f;
}

// Primary current below which the PZEM reports nothing at all.
inline float deadBandPrimary(const ChannelCal &c)
{
  return PZEM_START_A * channelScale(c);
}

// Smallest primary-current step the chain can resolve.
inline float resolutionPrimary(const ChannelCal &c)
{
  return PZEM_RESOLUTION_A * channelScale(c);
}

// Primary current at which the PZEM runs out of range.
inline float overRangePrimary(const ChannelCal &c)
{
  return PZEM_RANGE_A * channelScale(c);
}

// Fraction of the PZEM's range used at a given primary current, 0..1.
inline float rangeUtilisation(const ChannelCal &c, float primary_A)
{
  return pzemSideCurrent(c, primary_A) / PZEM_RANGE_A;
}
