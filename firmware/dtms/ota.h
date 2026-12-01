#pragma once

#include <Arduino.h>
#include <Update.h>
#include <Preferences.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_task_wdt.h>
#include <mbedtls/sha256.h>

#include "config.h"
#include "api_config.h"
#include "ota_logic.h"
#include "modem_a7672s.h"

extern String g_deviceId;

// =====================================================================
//  OTA over the A7672S
//
//  Four things the previous implementation (include/ota.h) did not do.
//
//  1. Verify the image. The server computes a SHA-256 on upload and
//     returns it in the check response. The old device code parsed
//     firmware_url, version and size, and dropped sha256 on the floor,
//     validating only the byte count. A download of the right length but
//     wrong content flashed and booted. On a pole-mounted unit that is a
//     remote brick and a truck roll, and the data needed to prevent it
//     was already on the wire.
//
//  2. Use HTTP range requests. The download endpoint has supported
//     ?start=&end= with 206 responses all along. The old code instead
//     re-fetched the entire object up to 20 times while trying to read at
//     increasing offsets out of the modem's own HTTP buffer, which is
//     why it needed a two-phase strategy and still gave up with
//     "Incomplete". Each block is now an independent bounded transaction
//     and the modem buffer never holds more than one.
//
//  3. Survive a bad image. The old code called Update.end() and
//     restarted. If the new firmware panicked in setup() the device was
//     gone. Now the new image must certify itself before the old one is
//     abandoned, and a panic loop rolls back automatically.
//
//  4. Stop retrying a broken release. The old code polled every 60 s and
//     had no memory of failure, so a bad version that stayed marked
//     latest would be downloaded and flashed forever, across the fleet.
//
//  Commit protocol
//
//     download -> hash -> verify -> Update.end()
//       -> record {pending version, previous partition} in NVS
//       -> reboot
//     new image: otaBootGate() runs before anything that can panic
//       -> increments a boot counter
//       -> over budget? restore the previous partition and reboot
//     new image proves itself (meters read and a telemetry POST accepted)
//       -> otaConfirm() clears the marker and reports success
//
//  This works whether or not the bootloader's own rollback is compiled
//  in. See the README: enabling CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE
//  adds a second layer, and otaConfirm() cancels that too.
// =====================================================================

#ifndef OTA_BLOCK_SIZE
#define OTA_BLOCK_SIZE 32768
#endif

#ifndef OTA_MAX_BOOT_ATTEMPTS
#define OTA_MAX_BOOT_ATTEMPTS 3
#endif

// Refuse to start a download below this signal level. A download that
// fails at 90% has cost the same airtime as one that succeeded.
#ifndef OTA_MIN_RSSI_DBM
#define OTA_MIN_RSSI_DBM -103
#endif

#ifndef OTA_MIN_FREE_HEAP
#define OTA_MIN_FREE_HEAP 40000
#endif

// Give up on the whole download after this long regardless of progress.
#ifndef OTA_TOTAL_DEADLINE_MS
#define OTA_TOTAL_DEADLINE_MS 900000 // 15 min
#endif

struct OtaManifest
{
  char version[16];
  char sha256[65];
  size_t size;
  String url; // carries a short-lived JWT, so not a fixed buffer
};

enum OtaOutcome
{
  OTA_IDLE,
  OTA_NO_UPDATE,
  OTA_REFUSED,   // preflight said no
  OTA_FAILED,
  OTA_FLASHED,   // written and verified; reboot pending
};

static Preferences g_otaPrefs;
static volatile bool g_otaRunning = false;
static String g_otaStatus = "idle";

// ---------------------------------------------------------------------
//  NVS state
// ---------------------------------------------------------------------

struct OtaState
{
  char pendingVersion[16];
  char prevPartition[20];
  uint8_t bootCount;
  char failedVersion[16];
  uint8_t failedCount;
};

inline void otaStateLoad(OtaState &s)
{
  memset(&s, 0, sizeof(s));
  g_otaPrefs.begin("ota", true);
  size_t len = g_otaPrefs.getBytesLength("state");
  if (len == sizeof(s)) g_otaPrefs.getBytes("state", &s, sizeof(s));
  g_otaPrefs.end();

  // Defend the string fields: a truncated write must not leave an
  // unterminated buffer that later gets printed or compared.
  s.pendingVersion[sizeof(s.pendingVersion) - 1] = '\0';
  s.prevPartition[sizeof(s.prevPartition) - 1] = '\0';
  s.failedVersion[sizeof(s.failedVersion) - 1] = '\0';
}

inline void otaStateSave(const OtaState &s)
{
  g_otaPrefs.begin("ota", false);
  g_otaPrefs.putBytes("state", &s, sizeof(s));
  g_otaPrefs.end();
}

inline void otaRecordFailure(const char *version, const char *reason)
{
  OtaState s;
  otaStateLoad(s);

  if (otaVersionEqual(version, s.failedVersion))
  {
    if (s.failedCount < 255) s.failedCount++;
  }
  else
  {
    strncpy(s.failedVersion, version, sizeof(s.failedVersion) - 1);
    s.failedVersion[sizeof(s.failedVersion) - 1] = '\0';
    s.failedCount = 1;
  }

  s.pendingVersion[0] = '\0';
  s.bootCount = 0;
  otaStateSave(s);

  Serial.printf("[OTA] failure %u/%u for v%s: %s\n", s.failedCount,
                OTA_MAX_ATTEMPTS_PER_VERSION, version, reason);
}

// ---------------------------------------------------------------------
//  Server reporting
// ---------------------------------------------------------------------

inline void otaReport(const char *status, const String &detail)
{
  if (!modemLinkHealthy()) return;

  String body;
  body.reserve(256);
  body += "{\"device_id\":\"" + g_deviceId + "\"";
  body += ",\"current_version\":\"" DTMS_FW_VERSION "\"";
  body += ",\"status\":\"" + String(status) + "\"";
  body += ",\"detail\":\"" + detail + "\"";
  body += "}";

  modemHttpPost(String(API_SERVER) + API_FW_STATUS_PATH, body, nullptr);
}

// ---------------------------------------------------------------------
//  Boot gate
//
//  Must be the first thing setup() does after Serial, and before any
//  subsystem that can panic. If the new image crashes in setup(), this
//  is the only code that still runs, and the boot counter is what breaks
//  the loop.
// ---------------------------------------------------------------------

inline const esp_partition_t *otaFindPartitionByLabel(const char *label)
{
  if (!label || !*label) return nullptr;
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP,
                                  ESP_PARTITION_SUBTYPE_ANY, label);
}

inline void otaBootGate()
{
  OtaState s;
  otaStateLoad(s);

  if (s.pendingVersion[0] == '\0') return; // normal boot

  const esp_partition_t *running = esp_ota_get_running_partition();
  const char *runningLabel = running ? running->label : "?";

  // The bootloader may already have reverted us. If the image now running
  // is the one we were meant to replace, the new image never got far
  // enough to certify itself.
  bool rolledBack = !otaVersionEqual(DTMS_FW_VERSION, s.pendingVersion);

  if (rolledBack)
  {
    Serial.printf("[OTA] rolled back to v%s; v%s never confirmed\n",
                  DTMS_FW_VERSION, s.pendingVersion);
    otaRecordFailure(s.pendingVersion, "did not confirm after flash");
    return;
  }

  s.bootCount++;
  otaStateSave(s); // persist before doing anything that might crash

  Serial.printf("[OTA] v%s on probation, boot attempt %u/%u (partition %s)\n",
                s.pendingVersion, s.bootCount, OTA_MAX_BOOT_ATTEMPTS,
                runningLabel);

  if (s.bootCount <= OTA_MAX_BOOT_ATTEMPTS) return; // let it try to confirm

  // Out of attempts. Put the previous image back.
  Serial.println(F("[OTA] probation failed; restoring previous partition"));

  const esp_partition_t *prev = otaFindPartitionByLabel(s.prevPartition);
  if (!prev)
  {
    // esp_ota_get_last_invalid_partition is the fallback when the label
    // was never recorded or no longer resolves.
    prev = esp_ota_get_last_invalid_partition();
  }

  char failed[16];
  strncpy(failed, s.pendingVersion, sizeof(failed) - 1);
  failed[sizeof(failed) - 1] = '\0';
  otaRecordFailure(failed, "boot probation exhausted");

  if (prev && esp_ota_set_boot_partition(prev) == ESP_OK)
  {
    Serial.printf("[OTA] booting %s instead\n", prev->label);
    delay(500);
    ESP.restart();
  }
  else
  {
    // Nothing to fall back to. Carry on and hope the image is merely
    // slow to confirm rather than broken; there is no better option and
    // bootlooping deliberately would be worse.
    Serial.println(F("[OTA] no previous partition available; continuing"));
  }
}

// Called once the new image has demonstrated it works: meters reading and
// a telemetry POST accepted by the server. Clears probation and, if the
// bootloader rollback feature is compiled in, cancels that too.
inline void otaConfirm()
{
  OtaState s;
  otaStateLoad(s);
  if (s.pendingVersion[0] == '\0') return;

  bool isUs = otaVersionEqual(DTMS_FW_VERSION, s.pendingVersion);

  Serial.printf("[OTA] confirming v%s after %u boot(s)\n", s.pendingVersion,
                s.bootCount);

  String confirmed(s.pendingVersion);

  s.pendingVersion[0] = '\0';
  s.bootCount = 0;
  if (isUs)
  {
    // A version that confirmed is no longer a failing version.
    s.failedVersion[0] = '\0';
    s.failedCount = 0;
  }
  otaStateSave(s);

  // Returns an error when CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE is off,
  // which is the Arduino default. Harmless either way.
  esp_ota_mark_app_valid_cancel_rollback();

  otaReport("success", confirmed);
}

inline bool otaPendingConfirmation()
{
  OtaState s;
  otaStateLoad(s);
  return s.pendingVersion[0] != '\0';
}

// ---------------------------------------------------------------------
//  Manifest from the server
// ---------------------------------------------------------------------

static bool otaExtractString(const String &json, const char *key, char *out,
                             size_t outSize)
{
  String needle = String("\"") + key + "\":\"";
  int i = json.indexOf(needle);
  if (i < 0) return false;
  int start = i + needle.length();
  int end = json.indexOf('"', start);
  if (end <= start) return false;

  String v = json.substring(start, end);
  if (v.length() >= outSize) return false;
  strncpy(out, v.c_str(), outSize - 1);
  out[outSize - 1] = '\0';
  return true;
}

static bool otaExtractNumber(const String &json, const char *key, size_t &out)
{
  String needle = String("\"") + key + "\":";
  int i = json.indexOf(needle);
  if (i < 0) return false;
  int p = i + needle.length();
  while (p < (int)json.length() && (json[p] == ' ' || json[p] == '\t')) p++;

  int start = p;
  while (p < (int)json.length() && isDigit(json[p])) p++;
  if (p == start) return false;

  out = (size_t)json.substring(start, p).toInt();
  return true;
}

// Build a manifest from an `ota` command's params rather than from
// /firmware/check. The command response looks like:
//
//   {"command":{"id":"..","type":"ota","params":{
//      "version":"3.0.1","firmware_url":"https://..","size":N,
//      "sha256":".."}}}
//
// Server-side, a command may name a specific version, so honouring these
// params is what makes a targeted rollout possible. /firmware/check only
// ever answers with the channel's latest.
inline bool otaManifestFromCommand(const String &json, OtaManifest &m)
{
  char url[320];
  if (!otaExtractString(json, "firmware_url", url, sizeof(url))) return false;
  if (!otaExtractString(json, "sha256", m.sha256, sizeof(m.sha256))) return false;
  if (!otaExtractNumber(json, "size", m.size)) return false;

  // "version" is optional in the command params. Without it there is no
  // way to apply the attempt budget or the probation marker, both of
  // which are keyed by version, so treat it as required here.
  if (!otaExtractString(json, "version", m.version, sizeof(m.version)))
    return false;

  m.url = String(url);
  return true;
}

inline bool otaCheck(OtaManifest &m)
{
  if (!modemLinkHealthy()) return false;

  String body = "{\"device_id\":\"" + g_deviceId + "\"" +
                ",\"current_version\":\"" DTMS_FW_VERSION "\"" +
                ",\"channel\":\"" DTMS_FW_CHANNEL "\"}";

  String resp;
  int code = modemHttpPost(String(API_SERVER) + API_FW_CHECK_PATH, body, &resp);
  if (code < 200 || code >= 300) return false;
  if (resp.indexOf("\"update_available\":true") < 0) return false;

  char url[320];
  if (!otaExtractString(resp, "firmware_url", url, sizeof(url)) ||
      !otaExtractString(resp, "version", m.version, sizeof(m.version)) ||
      !otaExtractString(resp, "sha256", m.sha256, sizeof(m.sha256)) ||
      !otaExtractNumber(resp, "size", m.size))
  {
    // The old code treated a missing size as a warning and carried on
    // with size 0, and never looked for sha256 at all. Both are now
    // hard requirements: without them the image cannot be verified, and
    // an unverifiable image is not worth flashing.
    Serial.println(F("[OTA] manifest incomplete (need url, version, size, sha256)"));
    return false;
  }

  m.url = String(url);
  return true;
}

// ---------------------------------------------------------------------
//  Preflight
// ---------------------------------------------------------------------

inline bool otaPreflight(const OtaManifest &m, String &why)
{
  if (!otaVersionPlausible(m.version)) { why = "bad version string"; return false; }
  if (!otaIsHexDigest(m.sha256)) { why = "bad sha256"; return false; }

  if (!otaVersionGreater(m.version, DTMS_FW_VERSION))
  {
    why = "not newer than " DTMS_FW_VERSION;
    return false;
  }

  OtaState s;
  otaStateLoad(s);

  if (s.pendingVersion[0] != '\0')
  {
    why = "v" + String(s.pendingVersion) + " still on probation";
    return false;
  }

  if (otaAttemptsExhausted(m.version, s.failedVersion, s.failedCount))
  {
    why = "v" + String(m.version) + " failed " + String(s.failedCount) +
          " times; not retrying";
    return false;
  }

  if (m.size == 0) { why = "zero size"; return false; }

  const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);
  if (!target) { why = "no OTA partition"; return false; }
  if (m.size > target->size)
  {
    why = "image " + String((unsigned)m.size) + " B exceeds partition " +
          String((unsigned)target->size) + " B";
    return false;
  }

  if (ESP.getFreeHeap() < OTA_MIN_FREE_HEAP)
  {
    why = "free heap " + String(ESP.getFreeHeap()) + " below floor";
    return false;
  }

  if (g_modem.rssi_dbm != 0 && g_modem.rssi_dbm < OTA_MIN_RSSI_DBM)
  {
    why = "RSSI " + String(g_modem.rssi_dbm) + " dBm below floor";
    return false;
  }

  return true;
}

// ---------------------------------------------------------------------
//  Download
// ---------------------------------------------------------------------

struct OtaSinkCtx
{
  mbedtls_sha256_context *sha;
  size_t written;
  size_t expected;
  bool flashError;
};

static bool otaBlockSink(const uint8_t *data, size_t len, void *ctx)
{
  OtaSinkCtx *c = (OtaSinkCtx *)ctx;

  if (c->written + len > c->expected)
  {
    // The server sent more than the manifest promised. Refuse rather
    // than overrun the partition.
    Serial.println(F("[OTA] body longer than declared size"));
    c->flashError = true;
    return false;
  }

  if (Update.write((uint8_t *)data, len) != len)
  {
    Serial.println(F("[OTA] flash write failed"));
    c->flashError = true;
    return false;
  }

  mbedtls_sha256_update(c->sha, data, len);
  c->written += len;
  return true;
}

// Append range parameters. The download URL already carries ?token=, so
// these always join with '&'. The endpoint slices [start, end).
static String otaRangeUrl(const String &base, const OtaBlock &b)
{
  return base + "&start=" + String((unsigned)b.start) + "&end=" +
         String((unsigned)b.end);
}

inline OtaOutcome otaRun(OtaManifest m)
{
  String why;
  if (!otaPreflight(m, why))
  {
    Serial.printf("[OTA] refused: %s\n", why.c_str());
    g_otaStatus = "refused: " + why;
    return OTA_REFUSED;
  }

  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *target = esp_ota_get_next_update_partition(nullptr);

  Serial.printf("[OTA] v%s -> v%s, %u bytes, %u blocks of %u, into %s\n",
                DTMS_FW_VERSION, m.version, (unsigned)m.size,
                (unsigned)otaBlockCount(m.size, OTA_BLOCK_SIZE),
                (unsigned)OTA_BLOCK_SIZE, target ? target->label : "?");

  g_otaRunning = true;
  g_otaStatus = "starting";
  otaReport("in_progress", String("v") + m.version);

  if (!Update.begin(m.size, U_FLASH))
  {
    otaRecordFailure(m.version, "Update.begin failed");
    otaReport("failed", "Update.begin");
    g_otaRunning = false;
    return OTA_FAILED;
  }

  // Plain mbedtls_sha256_* names rather than the _ret suffixed variants:
  // the suffixed ones were removed in mbedTLS 3.0 (ESP-IDF 5 / Arduino
  // core 3), while the plain names exist in both 2.x and 3.x.
  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0); // 0 = SHA-256, not SHA-224

  OtaSinkCtx ctx{&sha, 0, m.size, false};

  const uint32_t deadline = millis() + OTA_TOTAL_DEADLINE_MS;
  int lastPct = -1;
  uint8_t blockFailures = 0;
  bool ok = true;

  while (ctx.written < m.size)
  {
    esp_task_wdt_reset();

    if (millis() > deadline)
    {
      Serial.println(F("[OTA] overall deadline exceeded"));
      ok = false;
      break;
    }

    OtaBlock block;
    if (!otaPlanFrom(m.size, OTA_BLOCK_SIZE, ctx.written, block))
    {
      ok = false;
      break;
    }

    size_t before = ctx.written;
    int code = modemHttpGetStream(otaRangeUrl(m.url, block), otaBlockSink, &ctx);

    if (ctx.flashError)
    {
      ok = false;
      break;
    }

    // The download token lasts an hour; a slow 2G transfer can outlive
    // it. The old code noted "token may have expired" and gave up. Get a
    // fresh one and carry on from where we stopped.
    if (code == 401 || code == 403)
    {
      Serial.println(F("[OTA] download token rejected; refreshing"));
      OtaManifest fresh;
      if (otaCheck(fresh) && otaVersionEqual(fresh.version, m.version))
      {
        m.url = fresh.url;
        continue;
      }
      Serial.println(F("[OTA] could not refresh token"));
      ok = false;
      break;
    }

    size_t got = ctx.written - before;

    if (code < 200 || code >= 300 || got != block.length)
    {
      if (++blockFailures > 5)
      {
        Serial.printf("[OTA] block at %u failed repeatedly (code %d, %u/%u B)\n",
                      (unsigned)block.start, code, (unsigned)got,
                      (unsigned)block.length);
        ok = false;
        break;
      }

      // A short block means Update's write cursor and our offset have
      // diverged. Update.write() is an append-only stream with no notion
      // of offset, so there is no way to rewind it; the only safe move
      // is to restart the whole image.
      if (got != 0 && got != block.length)
      {
        Serial.printf("[OTA] partial block at %u (%u/%u B); restarting download\n",
                      (unsigned)block.start, (unsigned)got,
                      (unsigned)block.length);
        ok = false;
        break;
      }

      Serial.printf("[OTA] block at %u retry %u (code %d)\n",
                    (unsigned)block.start, blockFailures, code);
      modemHttpClose();
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }

    blockFailures = 0;

    int pct = (int)((ctx.written * 100ULL) / m.size);
    if (pct != lastPct)
    {
      lastPct = pct;
      g_otaStatus = String(pct) + "%";
      if (pct % 10 == 0)
        Serial.printf("[OTA] %d%% (%u/%u KB)\n", pct,
                      (unsigned)(ctx.written / 1024), (unsigned)(m.size / 1024));
    }
  }

  uint8_t digest[32];
  mbedtls_sha256_finish(&sha, digest);
  mbedtls_sha256_free(&sha);

  if (!ok || ctx.written != m.size)
  {
    Update.abort();
    otaRecordFailure(m.version, "download incomplete");
    otaReport("failed", "incomplete at " + String((unsigned)ctx.written) + "/" +
                            String((unsigned)m.size));
    g_otaRunning = false;
    g_otaStatus = "failed";
    return OTA_FAILED;
  }

  // ---- the check the old implementation did not have ----
  if (!otaDigestMatches(m.sha256, digest))
  {
    char actual[65];
    otaDigestToHex(digest, actual);
    Serial.printf("[OTA] digest mismatch\n  expected %s\n  actual   %s\n",
                  m.sha256, actual);
    Update.abort();
    otaRecordFailure(m.version, "sha256 mismatch");
    otaReport("failed", "sha256 mismatch");
    g_otaRunning = false;
    g_otaStatus = "failed: digest";
    return OTA_FAILED;
  }

  Serial.println(F("[OTA] sha256 verified"));

  if (Update.hasError() || !Update.end(true))
  {
    Serial.printf("[OTA] finalize failed: %s\n", Update.errorString());
    Update.abort();
    otaRecordFailure(m.version, "finalize failed");
    otaReport("failed", "finalize");
    g_otaRunning = false;
    return OTA_FAILED;
  }

  // Record probation before rebooting. From here on, the new image has
  // to prove itself or otaBootGate() will put this one back.
  OtaState s;
  otaStateLoad(s);
  strncpy(s.pendingVersion, m.version, sizeof(s.pendingVersion) - 1);
  s.pendingVersion[sizeof(s.pendingVersion) - 1] = '\0';
  strncpy(s.prevPartition, running ? running->label : "",
          sizeof(s.prevPartition) - 1);
  s.prevPartition[sizeof(s.prevPartition) - 1] = '\0';
  s.bootCount = 0;
  otaStateSave(s);

  Serial.printf("[OTA] v%s written and verified; rebooting on probation\n",
                m.version);
  g_otaStatus = "rebooting";
  g_otaRunning = false;
  return OTA_FLASHED;
}

inline bool otaBusy() { return g_otaRunning; }
inline const String &otaStatus() { return g_otaStatus; }
