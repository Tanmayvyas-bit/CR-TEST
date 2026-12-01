#pragma once

#include <Arduino.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include "config.h"
#include "measurement.h"
#include "wire_format.h"
#include "calibration.h"

// =====================================================================
//  Telemetry encoding and the store-and-forward spool
//
//  The record layout and the quantisation live in wire_format.h, which
//  has no Arduino dependency and is covered by host tests. This file adds
//  the JSON serialisation and the ring buffer around it.
//
//  The wire schema for a single sample is unchanged from the current
//  firmware, so the existing /api/data handler keeps working without a
//  backend change. Three fields are added that the current backend will
//  ignore:
//
//    ts        device UTC timestamp. A sample that arrives after an
//              outage is otherwise indistinguishable from a live one,
//              and the whole point of the spool is that they differ.
//    i_n_exp   neutral current implied by the three phase currents.
//              Lets the server detect a miswired or mis-scaled neutral
//              CT without a site visit.
//    flags     per-channel validity, saturation, clock state.
// =====================================================================

inline String recordToJson(const SpoolRecord &r, const String &deviceId)
{
  String p;
  p.reserve(640);

  p += "{\"device_id\":\"" + deviceId + "\"";
  p += ",\"fw_version\":\"" DTMS_FW_VERSION "\"";
  p += ",\"cmd\":1";
  if (r.flags & FLAG_CLOCK_OK) p += ",\"ts\":" + String(r.epoch_s);
  p += ",\"uptime\":" + String(r.uptime_s);

  static const char *const vk[3] = {"v1", "v2", "v3"};
  static const char *const ik[3] = {"i1", "i2", "i3"};
  static const char *const pk[3] = {"p1", "p2", "p3"};
  static const char *const ek[3] = {"e1", "e2", "e3"};
  static const char *const fk[3] = {"f1", "f2", "f3"};
  static const char *const qk[3] = {"pf1", "pf2", "pf3"};

  float freq = recFrequency(r);

  for (uint8_t i = 0; i < 3; i++)
  {
    p += ",\"" + String(vk[i]) + "\":" + String(recVoltage(r, i), 1);
    p += ",\"" + String(ik[i]) + "\":" + String(recCurrent(r, i), 2);
    p += ",\"" + String(pk[i]) + "\":" + String(recPower(r, i), 1);
    p += ",\"" + String(ek[i]) + "\":" + String(recEnergy(r, i), 2);
    p += ",\"" + String(fk[i]) + "\":" + String(freq, 2);
    p += ",\"" + String(qk[i]) + "\":" + String(recPf(r, i), 3);
  }

  p += ",\"i_n\":" + String(recCurrent(r, CH_N), 2);
  p += ",\"i_n_exp\":" + String(recExpectedNeutral(r), 2);
  p += ",\"flags\":" + String(r.flags);
  p += "}";

  return p;
}

// ---------------------------------------------------------------------
//  Ring buffer with flash backing
//
//  Filled at the upload cadence, not the sample cadence, so it drains
//  faster than it fills once the link returns.
// ---------------------------------------------------------------------
class Spool
{
public:
  bool begin()
  {
    _head = _tail = _count = 0;
    _dropped = 0;
    _sinceFlush = 0;

    _buf = (SpoolRecord *)heap_caps_malloc(sizeof(SpoolRecord) * SPOOL_CAPACITY,
                                           MALLOC_CAP_8BIT);
    if (!_buf)
    {
      Serial.println(F("[SPOOL] allocation failed; running without backlog"));
      return false;
    }

    _fsReady = LittleFS.begin(true);
    if (!_fsReady)
      Serial.println(F("[SPOOL] LittleFS unavailable; backlog will not survive reboot"));
    else
      restore();

    return true;
  }

  void push(const SpoolRecord &r)
  {
    if (!_buf) return;

    if (_count == SPOOL_CAPACITY)
    {
      // Full. Drop the oldest: current state is what the balancing loop
      // needs, and the alternative is refusing to record anything new.
      _tail = (_tail + 1) % SPOOL_CAPACITY;
      _count--;
      _dropped++;
    }

    _buf[_head] = r;
    _head = (_head + 1) % SPOOL_CAPACITY;
    _count++;

    if (++_sinceFlush >= SPOOL_FLUSH_EVERY)
    {
      persist();
      _sinceFlush = 0;
    }
  }

  bool peekOldest(SpoolRecord &out) const
  {
    if (!_buf || _count == 0) return false;
    out = _buf[_tail];
    return true;
  }

  void popOldest()
  {
    if (!_buf || _count == 0) return;
    _tail = (_tail + 1) % SPOOL_CAPACITY;
    _count--;
  }

  size_t count() const { return _count; }
  uint32_t dropped() const { return _dropped; }

  void persist()
  {
    if (!_fsReady || !_buf) return;

    File f = LittleFS.open(SPOOL_PATH, "w");
    if (!f) return;

    uint32_t n = _count;
    f.write((uint8_t *)&n, sizeof(n));
    for (size_t i = 0; i < _count; i++)
    {
      size_t idx = (_tail + i) % SPOOL_CAPACITY;
      f.write((uint8_t *)&_buf[idx], sizeof(SpoolRecord));
    }
    f.close();
  }

private:
  void restore()
  {
    File f = LittleFS.open(SPOOL_PATH, "r");
    if (!f) return;

    uint32_t n = 0;
    if (f.read((uint8_t *)&n, sizeof(n)) != sizeof(n) || n > SPOOL_CAPACITY)
    {
      f.close();
      return;
    }

    for (uint32_t i = 0; i < n; i++)
    {
      SpoolRecord r;
      if (f.read((uint8_t *)&r, sizeof(r)) != sizeof(r)) break;
      _buf[_head] = r;
      _head = (_head + 1) % SPOOL_CAPACITY;
      _count++;
    }
    f.close();
    Serial.printf("[SPOOL] restored %u records from flash\n", (unsigned)_count);
  }

  SpoolRecord *_buf = nullptr;
  size_t _head = 0, _tail = 0, _count = 0;
  uint32_t _dropped = 0;
  uint16_t _sinceFlush = 0;
  bool _fsReady = false;
};

static Spool g_spool;
