// =====================================================================
//  DTMS v3 — Distribution Transformer Monitoring System
//
//  ESP32 + 4x PZEM-004T (100 A) on 500/5 CTs + A7672S LTE Cat 1 / 2G
//
//  Measures R, Y, B and neutral at the transformer and uploads to the
//  DPS Cloud Optimization Engine.
//
//  Structure
//    config.h          pins, timing, task layout
//    api_config.h      server endpoints and device key
//    measurement.h     sample types, plausibility gate, neutral check
//    calibration.h     per-channel CT config in NVS
//    pzem_bus.h        four addressed meters on one Modbus bus
//    modem_a7672s.h    A7672S driver
//    telemetry.h       wire format and store-and-forward spool
//    console.h         serial commissioning
//
//  Two tasks, pinned to separate cores. Sampling must not be delayed by
//  the network: the previous firmware did its HTTP POST inline in loop()
//  with a 60 s action timeout, so a slow upload stalled measurement,
//  the display and the serial console together.
//
//    core 1  samplerTask   reads the meter bus on a fixed cadence
//    core 0  commsTask     owns the modem and may block freely
// =====================================================================

#include <Arduino.h>
#include <Wire.h>
#include "esp_task_wdt.h"

#include "config.h"
#include "api_config.h"
#include "measurement.h"
#include "calibration.h"
#include "pzem_bus.h"
#include "modem_a7672s.h"
#include "telemetry.h"

#if DTMS_HAS_LCD
#include <LiquidCrystal_I2C.h>
static LiquidCrystal_I2C lcd(LCD_I2C_ADDR, LCD_COLS, LCD_ROWS);
static bool g_lcdReady = false;
#endif

// Declared up here, not next to uploadRecord(), because the Arduino
// preprocessor injects generated function prototypes above the first
// function definition. A return type declared mid-file would not yet be
// visible at the point its prototype is emitted.
enum UploadResult
{
  UP_OK,    // accepted
  UP_DROP,  // rejected permanently; discard the record
  UP_RETRY, // transport or server failure; keep the record
};

// ---- shared state ----
TransformerSample g_latest;
String g_deviceId;

static SemaphoreHandle_t g_latestMutex;
static volatile bool g_forceUpload = false;
static volatile uint32_t g_lastUploadOk = 0;
static volatile uint32_t g_uploadsOk = 0;
static volatile uint32_t g_uploadsFail = 0;

// Not static: console.h declares it extern. A static definition with an
// extern declaration compiles here only because this is a single
// translation unit, and relying on that is asking for trouble later.
volatile bool g_otaRequested = false;

#include "ota.h"
#include "console.h"

// Set when an `ota` command arrived naming a specific build to install.
// Declared here rather than with the other shared state because
// OtaManifest is defined by ota.h above.
static OtaManifest g_pendingManifest;
static bool g_pendingManifestValid = false;

// =====================================================================
//  Device identity
// =====================================================================

static String deviceIdFromEfuse()
{
  uint64_t mac = ESP.getEfuseMac();
  uint8_t *b = (uint8_t *)&mac;
  char id[13];
  snprintf(id, sizeof(id), "%02X%02X%02X%02X%02X%02X",
           b[5], b[4], b[3], b[2], b[1], b[0]);
  return String(id);
}

// =====================================================================
//  Watchdog helpers
//
//  The ESP32 Arduino core changed the task watchdog signature in 3.x.
// =====================================================================

static void wdtInit()
{
#if defined(ESP_ARDUINO_VERSION_MAJOR) && ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_task_wdt_config_t cfg = {
      .timeout_ms = WDT_TIMEOUT_S * 1000,
      .idle_core_mask = 0,
      .trigger_panic = true,
  };
  esp_task_wdt_reconfigure(&cfg);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
}

// =====================================================================
//  Sampler task — core 1
// =====================================================================

static void samplerTask(void *)
{
  esp_task_wdt_add(NULL);

  TickType_t last = xTaskGetTickCount();

  for (;;)
  {
    esp_task_wdt_reset();

    TransformerSample s;
    pzemReadAll(s);
    s.epoch_s = modemEpochNow();

    if (xSemaphoreTake(g_latestMutex, pdMS_TO_TICKS(50)) == pdTRUE)
    {
      g_latest = s;
      xSemaphoreGive(g_latestMutex);
    }

    // Sampling normally does not touch the spool. The comms task decides
    // what to keep, at the upload cadence rather than the sample cadence:
    // a spool filled at 1 Hz and drained at the upload interval could
    // never catch up after an outage.
    //
    // The exception is an OTA download, which occupies the comms task for
    // minutes at a time with the link up. Nothing would be spooled and
    // nothing uploaded, so a firmware update would punch a hole in the
    // history exactly as an outage does.
    if (otaBusy())
    {
      static uint32_t lastOtaSpool = 0;
      uint32_t now = millis();
      if (now - lastOtaSpool >= g_cal.upload_interval_ms)
      {
        lastOtaSpool = now;
        g_spool.push(encodeSample(s, s.epoch_s));
      }
    }

    // A neutral current above the threshold means the transformer is well
    // out of balance, which is exactly when the optimisation engine wants
    // fresh data rather than a sample up to one upload interval stale.
    if (s.ch[CH_N].valid && s.ch[CH_N].current >= FAST_UPLOAD_NEUTRAL_A)
      g_forceUpload = true;

    vTaskDelayUntil(&last, pdMS_TO_TICKS(SAMPLE_INTERVAL_MS));
  }
}

// Snapshot the most recent sample under the mutex.
static bool snapshotLatest(TransformerSample &out)
{
  if (xSemaphoreTake(g_latestMutex, pdMS_TO_TICKS(100)) != pdTRUE) return false;
  out = g_latest;
  xSemaphoreGive(g_latestMutex);
  return true;
}

// =====================================================================
//  Comms task — core 0
// =====================================================================

static void handleCommandJson(const String &body)
{
  // Deliberately a substring scan rather than a JSON parse: the command
  // set is tiny and this avoids pulling ArduinoJson into the hot path.
  if (body.indexOf("\"type\"") < 0) return;

  if (body.indexOf("\"restart\"") >= 0)
  {
    Serial.println(F("[CMD] restart"));
    g_spool.persist();
    calSave();
    delay(300);
    ESP.restart();
  }
  else if (body.indexOf("\"reset_energy\"") >= 0)
  {
    Serial.println(F("[CMD] reset_energy"));
    TransformerSample s;
    if (snapshotLatest(s))
    {
      for (uint8_t c = 0; c < 3; c++)
        g_cal.ch[c].energy_offset_kwh += s.ch[c].energy;
      calSave();
    }
  }
  else if (body.indexOf("\"ota\"") >= 0)
  {
    // Flagged rather than run inline: this is called from inside an
    // upload, and starting a multi-minute download from there would
    // reenter the modem driver while it is mid-transaction.
    Serial.println(F("[CMD] ota requested"));

    // The command carries firmware_url, size and sha256 when the server
    // has a build for us. Keep them: that is how a targeted rollout of a
    // specific version works. Falling back to /firmware/check would
    // always fetch the channel's latest instead, silently turning a
    // pinned deployment into "whatever is newest".
    if (otaManifestFromCommand(body, g_pendingManifest))
    {
      g_pendingManifestValid = true;
      Serial.printf("[CMD] ota pinned to v%s\n", g_pendingManifest.version);
    }
    else
    {
      g_pendingManifestValid = false;
    }

    g_otaRequested = true;
  }
}

static UploadResult uploadRecord(const SpoolRecord &r)
{
  String body = recordToJson(r, g_deviceId);
  String resp;
  int code = modemHttpPost(String(API_SERVER) + API_DATA_PATH, body, &resp);

  if (code >= 200 && code < 300)
  {
    g_uploadsOk++;
    g_lastUploadOk = millis();

    // An accepted telemetry POST is the strongest proof a freshly
    // flashed image actually works: the meter bus produced a plausible
    // sample and the server took it. That is the signal that ends
    // probation, so a new build is only trusted once it has done the
    // job rather than merely reached setup().
    if (otaPendingConfirmation()) otaConfirm();

    if (resp.length()) handleCommandJson(resp);
    return UP_OK;
  }

  g_uploadsFail++;

  // 4xx means the server rejected this payload and will reject it again.
  // Discard it rather than wedging the queue behind something unsendable.
  if (code >= 400 && code < 500)
  {
    Serial.printf("[UP] %d, dropping record\n", code);
    return UP_DROP;
  }

  Serial.printf("[UP] failed (code %d)\n", code);
  return UP_RETRY;
}

static void sendHeartbeat()
{
  String body;
  body.reserve(256);
  body += "{\"device_id\":\"" + g_deviceId + "\"";
  body += ",\"fw_version\":\"" DTMS_FW_VERSION "\"";
  body += ",\"wifi_status\":\"";
  body += modemLinkHealthy() ? "connected" : "disconnected";
  body += "\"";
  body += ",\"free_heap\":" + String(ESP.getFreeHeap());
  body += ",\"uptime\":" + String(millis() / 1000);
  body += ",\"rssi\":" + String(g_modem.rssi_dbm);
  body += ",\"operator\":\"" + String(g_modem.operatorName) + "\"";
  body += ",\"rat\":\"" + String(g_modem.rat) + "\"";
  body += ",\"spool\":" + String((unsigned)g_spool.count());
  body += ",\"spool_dropped\":" + String((unsigned long)g_spool.dropped());
  body += ",\"uploads_ok\":" + String((unsigned long)g_uploadsOk);
  body += ",\"uploads_fail\":" + String((unsigned long)g_uploadsFail);
  body += "}";

  modemHttpPost(String(API_SERVER) + API_HEARTBEAT_PATH, body, nullptr);
}

static void pollCommands()
{
  String url = String(API_SERVER) + API_COMMANDS_PATH + "/" + g_deviceId +
               "?device_id=" + g_deviceId + "&api_key=" + DEVICE_API_KEY;
  String resp;
  if (modemHttpGet(url, &resp) == 200 && resp.length())
    handleCommandJson(resp);
}

// Run an OTA cycle. Called only from the comms task, between uploads, so
// the modem is never reentered mid-transaction.
static void serviceOta()
{
  OtaManifest m;

  if (g_pendingManifestValid)
  {
    m = g_pendingManifest;
    g_pendingManifestValid = false;
    Serial.printf("[OTA] installing pinned v%s (%u B)\n", m.version,
                  (unsigned)m.size);
  }
  else if (otaCheck(m))
  {
    Serial.printf("[OTA] server offers v%s (%u B)\n", m.version,
                  (unsigned)m.size);
  }
  else
  {
    Serial.println(F("[OTA] no update available"));
    return;
  }

  if (otaRun(m) == OTA_FLASHED)
  {
    g_spool.persist(); // do not lose the backlog across the reboot
    calSave();
    delay(500);
    ESP.restart();
  }
}

static void commsTask(void *)
{
  esp_task_wdt_add(NULL);

  uint32_t lastUploadAttempt = 0;
  uint32_t lastCommandPoll = 0;
  uint32_t lastHeartbeat = 0;
  uint32_t lastModemRetry = 0;
  uint32_t lastOtaCheck = 0;
  uint8_t consecutiveFailures = 0;

  if (modemPowerOn()) modemAttach();

  for (;;)
  {
    esp_task_wdt_reset();
    uint32_t now = millis();

    // ---- link recovery ----
    if (!modemLinkHealthy())
    {
      // Keep recording at the upload cadence while the link is down, so
      // the outage leaves a gap in the uplink rather than in the history.
      if (now - lastUploadAttempt >= g_cal.upload_interval_ms)
      {
        lastUploadAttempt = now;
        TransformerSample s;
        if (snapshotLatest(s)) g_spool.push(encodeSample(s, s.epoch_s));
      }

      if (now - lastModemRetry >= MODEM_RETRY_INTERVAL_MS)
      {
        lastModemRetry = now;
        Serial.println(F("[MODEM] link down, retrying"));

        // Escalate: re-attach a few times, then cycle the radio. A
        // A7672S that has lost the bearer usually comes back on attach;
        // one that has stopped answering AT needs PWRKEY.
        if (consecutiveFailures >= 3)
        {
          modemHardReset();
          consecutiveFailures = 0;
          if (modemPowerOn()) modemAttach();
        }
        else if (!g_modem.powered)
        {
          if (modemPowerOn()) modemAttach();
        }
        else
        {
          modemAttach();
        }

        if (!modemLinkHealthy()) consecutiveFailures++;
        else consecutiveFailures = 0;
      }

      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }

    // ---- upload ----
    // On a 2G bearer a TLS handshake plus a 600 byte POST does not fit in
    // the LTE cadence. Stretch the interval rather than accumulating
    // timeouts and spooling records we will never catch up on.
    uint32_t interval = g_cal.upload_interval_ms;
    if (modemOnSlowBearer()) interval *= SLOW_BEARER_INTERVAL_FACTOR;

    bool due = (now - lastUploadAttempt >= interval);
    if (due || g_forceUpload)
    {
      lastUploadAttempt = now;
      g_forceUpload = false;

      // Live sample first, so the server always holds current state even
      // when there is a backlog behind it.
      TransformerSample s;
      if (snapshotLatest(s))
      {
        SpoolRecord live = encodeSample(s, s.epoch_s);
        UploadResult res = uploadRecord(live);

        if (res == UP_RETRY)
        {
          // Preserve it and let the backlog drain handle it later.
          g_spool.push(live);
          consecutiveFailures++;
          vTaskDelay(pdMS_TO_TICKS(200));
          continue;
        }
        consecutiveFailures = 0;
      }

      // Then drain the backlog oldest-first, within a bounded budget so a
      // long outage does not starve the command poll or the heartbeat.
      uint8_t sent = 0;
      while (sent < UPLOAD_BATCH_MAX && g_spool.count() > 0)
      {
        esp_task_wdt_reset();

        SpoolRecord oldest;
        if (!g_spool.peekOldest(oldest)) break;

        UploadResult res = uploadRecord(oldest);
        if (res == UP_RETRY) break;

        g_spool.popOldest();
        sent++;
      }

      if (sent)
      {
        g_spool.persist();
        Serial.printf("[UP] drained %u backlog records, %u left\n", sent,
                      (unsigned)g_spool.count());
      }
    }

    // ---- command poll ----
    if (now - lastCommandPoll >= COMMAND_POLL_INTERVAL_MS)
    {
      lastCommandPoll = now;
      pollCommands();
    }

    // ---- OTA ----
    // Pushed via the command channel, which already polls every 30 s.
    // The periodic check is only a backstop for a device that missed its
    // command: the old firmware polled /firmware/check every 60 s, which
    // is 1,440 POSTs a day per device purely to be told there is nothing
    // to do.
    bool otaDue = (now - lastOtaCheck >= OTA_CHECK_INTERVAL_MS);
    if (g_otaRequested || otaDue)
    {
      g_otaRequested = false;
      lastOtaCheck = now;
      serviceOta();
      continue;
    }

    // ---- heartbeat ----
    if (now - lastHeartbeat >= HEARTBEAT_INTERVAL_MS)
    {
      lastHeartbeat = now;
      g_modem.rssi_dbm = modemParseCsq();
      modemReadRat(); // the bearer can change under us without a reattach
      if (g_modem.epochAtSync_s == 0) modemSyncClock();
      sendHeartbeat();
    }

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// =====================================================================
//  Display
// =====================================================================

#if DTMS_HAS_LCD
static void lcdInit()
{
  Wire.begin(LCD_SDA_PIN, LCD_SCL_PIN);
  Wire.setClock(100000);
  lcd.init();
  lcd.backlight();
  lcd.clear();
  g_lcdReady = true;
}

static void lcdUpdate()
{
  if (!g_lcdReady) return;

  static uint32_t lastDraw = 0;
  static uint32_t lastFlip = 0;
  static uint8_t page = 0;

  uint32_t now = millis();
  if (now - lastDraw < 500) return;
  lastDraw = now;

  if (now - lastFlip >= 5000)
  {
    page ^= 1;
    lastFlip = now;
    lcd.clear();
  }

  TransformerSample s;
  if (xSemaphoreTake(g_latestMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
  s = g_latest;
  xSemaphoreGive(g_latestMutex);

  char line[LCD_COLS + 1];

  if (page == 0)
  {
    for (uint8_t i = 0; i < 3; i++)
    {
      snprintf(line, sizeof(line), "%s:%4.0fV %6.1fA", channelName(i),
               s.ch[i].voltage, s.ch[i].current);
      lcd.setCursor(0, i);
      lcd.print(line);
    }
    snprintf(line, sizeof(line), "N:%6.2fA exp%6.2f", s.ch[CH_N].current,
             sampleExpectedNeutral(s));
    lcd.setCursor(0, 3);
    lcd.print(line);
  }
  else
  {
    snprintf(line, sizeof(line), "ID %s", g_deviceId.c_str());
    lcd.setCursor(0, 0);
    lcd.print(line);

    snprintf(line, sizeof(line), "NET %s %ddBm",
             modemLinkHealthy() ? "UP  " : "DOWN", g_modem.rssi_dbm);
    lcd.setCursor(0, 1);
    lcd.print(line);

    snprintf(line, sizeof(line), "QUEUE %-5u OK %lu", (unsigned)g_spool.count(),
             (unsigned long)g_uploadsOk);
    lcd.setCursor(0, 2);
    lcd.print(line);

    snprintf(line, sizeof(line), "FW %s %s", DTMS_FW_VERSION,
             g_lastUploadOk && millis() - g_lastUploadOk < 60000 ? "SYNC" : "....");
    lcd.setCursor(0, 3);
    lcd.print(line);
  }
}
#endif

// =====================================================================
//  Setup
// =====================================================================

void setup()
{
  Serial.begin(115200);
  delay(300);

  // Before anything else that could panic. If a freshly flashed image
  // crashes during setup, this is the only code that still gets to run,
  // and its boot counter is what breaks the loop and restores the
  // previous partition.
  otaBootGate();

  g_deviceId = deviceIdFromEfuse();

  Serial.println();
  Serial.println(F("====================================="));
  Serial.println(F("  Chetrika Rayz DTMS"));
  Serial.printf("  Device   : %s\n", g_deviceId.c_str());
  Serial.printf("  Firmware : %s (%s)\n", DTMS_FW_VERSION, DTMS_FW_CHANNEL);
  Serial.printf("  Server   : %s\n", API_SERVER);
  if (otaPendingConfirmation())
    Serial.println(F("  OTA      : on probation, pending confirmation"));
  Serial.println(F("  Type 'h' for the console"));
  Serial.println(F("====================================="));

  calLoad();
  calReport();

  g_latestMutex = xSemaphoreCreateMutex();
  memset(&g_latest, 0, sizeof(g_latest));

  pzemBusBegin();
  g_spool.begin();

#if DTMS_HAS_LCD
  lcdInit();
  lcd.setCursor(0, 0);
  lcd.print("Chetrika Rayz DTMS");
  lcd.setCursor(0, 1);
  lcd.print("Starting...");
#endif

  wdtInit();

  xTaskCreatePinnedToCore(samplerTask, "sampler", SAMPLER_STACK, nullptr,
                          SAMPLER_PRIORITY, nullptr, SAMPLER_CORE);
  xTaskCreatePinnedToCore(commsTask, "comms", COMMS_STACK, nullptr,
                          COMMS_PRIORITY, nullptr, COMMS_CORE);

  esp_task_wdt_add(NULL); // watch loop() too
}

// =====================================================================
//  Loop — console and display only. Both real jobs live in tasks.
// =====================================================================

void loop()
{
  esp_task_wdt_reset();
  consolePoll();

#if DTMS_HAS_LCD
  lcdUpdate();
#endif

  delay(20);
}
