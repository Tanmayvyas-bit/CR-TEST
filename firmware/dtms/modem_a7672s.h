#pragma once

#include <Arduino.h>
#include <time.h>
#include "config.h"
#include "calibration.h"

// =====================================================================
//  A7672S driver
//
//  SIMCom A7672S, LTE Cat 1 on the ASR1603 platform, supporting
//  LTE-FDD / GSM / GPRS / EDGE. Same A76XX family and AT command manual
//  as the A7677S the previous firmware targeted, so the HTTP and TLS
//  sequences in include/simcom_gsm.h carry over unchanged. What differs
//  here is the plumbing around them.
//
//  The 2G fallback matters for this application. A pole-mounted unit on
//  a rural distribution transformer cannot be relied on to have LTE
//  coverage, and an LTE-only module at such a site simply goes dark.
//  AT+CNMP=2 leaves the module free to attach on either, preferring LTE.
//
//  Changes from include/simcom_gsm.h:
//
//  1. PWRKEY is driven. The old driver assumed the modem was already
//     powered and had no way to recover a wedged radio short of cutting
//     power to the enclosure.
//  2. Reads terminate on the response terminator instead of always
//     burning the full timeout. The old SIM check alone cost a guaranteed
//     five seconds of every init attempt.
//  3. Network mode is set explicitly to automatic, and the radio access
//     technology actually in use is read back with AT+CPSI and reported.
//     A unit that has quietly fallen back to GPRS behaves very
//     differently from one on LTE, and the server should know which.
//  4. Registration is checked with AT+CEREG and AT+CREG. EPS registration
//     covers the LTE attach, circuit-switched registration covers the 2G
//     attach, and either one is sufficient.
//  5. Network time is read with AT+CCLK and used to stamp samples. Without
//     it, a batch spooled through an outage arrives with no indication of
//     when any of it was measured.
//  6. Default baud stays at 115200. The old driver pushed the link to
//     921600 via AT+IPREX; at that rate a marginal UART corrupts AT
//     responses in ways that present as network faults.
//
//  This driver runs on the comms task and is free to block. Nothing here
//  may be called from the sampler task.
// =====================================================================

static HardwareSerial ModemSerial(MODEM_UART_NUM);

struct ModemState
{
  bool powered;
  bool registered;
  bool dataUp;
  bool httpSession;
  int rssi_dbm;
  uint32_t epochAtSync_s;
  uint32_t millisAtSync;
  char operatorName[24];
  char rat[12]; // "LTE", "GSM", "NO SERVICE"
};

static ModemState g_modem;

// ---------------------------------------------------------------------
//  Low-level AT transport
// ---------------------------------------------------------------------

inline void modemFlushInput()
{
  while (ModemSerial.available()) ModemSerial.read();
}

// Send a command and collect the response until it terminates or the
// timeout expires. Returns as soon as a terminator is seen.
inline String atSend(const String &cmd, uint32_t timeout_ms = 2000,
                     const char *terminator = nullptr)
{
  modemFlushInput();
  ModemSerial.println(cmd);

  String resp;
  resp.reserve(256);
  uint32_t start = millis();

  while (millis() - start < timeout_ms)
  {
    while (ModemSerial.available())
    {
      resp += (char)ModemSerial.read();

      if (terminator)
      {
        if (resp.indexOf(terminator) >= 0) return resp;
      }
      else if (resp.endsWith("\r\nOK\r\n") || resp.endsWith("\r\nERROR\r\n") ||
               resp.indexOf("+CME ERROR") >= 0 || resp.indexOf("+CMS ERROR") >= 0)
      {
        return resp;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  return resp;
}

inline bool atOk(const String &cmd, uint32_t timeout_ms = 2000)
{
  return atSend(cmd, timeout_ms).indexOf("OK") >= 0;
}

// Collect a response without sending anything and without flushing the
// input first. Needed after writing an HTTP body: the modem's OK is
// already in flight, so atSend() would discard it in modemFlushInput().
inline String atCollect(uint32_t timeout_ms)
{
  String resp;
  resp.reserve(64);
  uint32_t start = millis();

  while (millis() - start < timeout_ms)
  {
    while (ModemSerial.available())
    {
      resp += (char)ModemSerial.read();
      if (resp.indexOf("OK") >= 0 || resp.indexOf("ERROR") >= 0) return resp;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  return resp;
}

// Wait for the '>' or "DOWNLOAD" prompt the modem emits before accepting
// a payload body.
inline bool atWaitPrompt(uint32_t timeout_ms)
{
  String buf;
  uint32_t start = millis();
  while (millis() - start < timeout_ms)
  {
    while (ModemSerial.available())
    {
      char c = (char)ModemSerial.read();
      buf += c;
      if (c == '>' || buf.indexOf("DOWNLOAD") >= 0) return true;
      if (buf.indexOf("ERROR") >= 0) return false;
    }
    vTaskDelay(pdMS_TO_TICKS(2));
  }
  return false;
}

// ---------------------------------------------------------------------
//  Power control
// ---------------------------------------------------------------------

inline void modemPwrkeyPulse()
{
  const int asserted = MODEM_PWRKEY_ACTIVE_HIGH ? HIGH : LOW;
  const int released = MODEM_PWRKEY_ACTIVE_HIGH ? LOW : HIGH;

  pinMode(MODEM_PWRKEY_PIN, OUTPUT);
  digitalWrite(MODEM_PWRKEY_PIN, released);
  vTaskDelay(pdMS_TO_TICKS(100));
  digitalWrite(MODEM_PWRKEY_PIN, asserted);
  vTaskDelay(pdMS_TO_TICKS(MODEM_PWRKEY_PULSE_MS));
  digitalWrite(MODEM_PWRKEY_PIN, released);
}

inline bool modemRespondsToAT(uint8_t attempts = 3)
{
  for (uint8_t i = 0; i < attempts; i++)
  {
    if (atSend("AT", 1000).indexOf("OK") >= 0) return true;
    vTaskDelay(pdMS_TO_TICKS(500));
  }
  return false;
}

// Bring the radio up, pulsing PWRKEY if it is not already talking.
inline bool modemPowerOn()
{
  ModemSerial.setRxBufferSize(MODEM_RX_BUFFER);
  ModemSerial.begin(MODEM_BAUD_DEFAULT, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
  vTaskDelay(pdMS_TO_TICKS(200));

  if (modemRespondsToAT(2))
  {
    Serial.println(F("[MODEM] already powered"));
    g_modem.powered = true;
    return true;
  }

  Serial.println(F("[MODEM] pulsing PWRKEY"));
  modemPwrkeyPulse();

  uint32_t start = millis();
  while (millis() - start < MODEM_BOOT_WAIT_MS)
  {
    if (modemRespondsToAT(1))
    {
      Serial.printf("[MODEM] up after %lu ms\n", (unsigned long)(millis() - start));
      g_modem.powered = true;
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }

  Serial.println(F("[MODEM] no AT response after PWRKEY pulse"));
  g_modem.powered = false;
  return false;
}

// Pulse PWRKEY to power the modem down, then back up. The recovery path
// for a radio that has stopped responding.
inline void modemHardReset()
{
  Serial.println(F("[MODEM] hard reset"));
  g_modem = ModemState{};
  modemPwrkeyPulse();                  // power off
  vTaskDelay(pdMS_TO_TICKS(3000));
  modemPwrkeyPulse();                  // power on
  vTaskDelay(pdMS_TO_TICKS(MODEM_BOOT_WAIT_MS));
}

// ---------------------------------------------------------------------
//  Network attach
// ---------------------------------------------------------------------

inline int modemParseCsq()
{
  String r = atSend("AT+CSQ", 2000);
  int i = r.indexOf("+CSQ:");
  if (i < 0) return 0;
  int rssi = r.substring(i + 5, r.indexOf(',', i)).toInt();
  if (rssi == 99) return 0;
  return -113 + 2 * rssi; // 3GPP TS 27.007 mapping
}

// Read the radio access technology actually in use. AT+CPSI returns the
// serving cell summary, whose first field is the RAT:
//   +CPSI: LTE,Online,404-45,...
//   +CPSI: GSM,Online,404-45,...
//   +CPSI: NO SERVICE,Online
inline void modemReadRat()
{
  String r = atSend("AT+CPSI?", 3000);
  int i = r.indexOf("+CPSI: ");
  if (i < 0)
  {
    g_modem.rat[0] = '\0';
    return;
  }

  int start = i + 7;
  int comma = r.indexOf(',', start);
  int eol = r.indexOf('\r', start);
  int end = (comma > 0 && (eol < 0 || comma < eol)) ? comma : (eol > 0 ? eol : r.length());

  String rat = r.substring(start, end);
  rat.trim();
  strncpy(g_modem.rat, rat.c_str(), sizeof(g_modem.rat) - 1);
  g_modem.rat[sizeof(g_modem.rat) - 1] = '\0';
}

// True when the bearer is 2G. A TLS handshake plus a 600 byte POST over
// GPRS does not fit in the LTE upload cadence, so the comms task stretches
// its interval rather than queueing failures.
inline bool modemOnSlowBearer()
{
  return strncmp(g_modem.rat, "GSM", 3) == 0 ||
         strncmp(g_modem.rat, "EDGE", 4) == 0 ||
         strncmp(g_modem.rat, "GPRS", 4) == 0;
}

inline bool modemIsRegistered()
{
  // EPS registration first: this is the one that matters on an LTE
  // bearer. Fall back to circuit-switched registration for a 2G attach.
  String eps = atSend("AT+CEREG?", 2000);
  if (eps.indexOf("+CEREG: 0,1") >= 0 || eps.indexOf("+CEREG: 0,5") >= 0 ||
      eps.indexOf("+CEREG: 1,1") >= 0 || eps.indexOf("+CEREG: 1,5") >= 0)
    return true;

  String cs = atSend("AT+CREG?", 2000);
  return cs.indexOf("+CREG: 0,1") >= 0 || cs.indexOf("+CREG: 0,5") >= 0;
}

// Read network time and remember the offset so samples can be stamped.
inline bool modemSyncClock()
{
  String r = atSend("AT+CCLK?", 2000);
  int i = r.indexOf("+CCLK: \"");
  if (i < 0) return false;

  // Format: yy/MM/dd,hh:mm:ss+zz  (zz = quarter hours of UTC offset)
  int yy, MM, dd, hh, mm, ss, tz = 0;
  const char *s = r.c_str() + i + 8;
  if (sscanf(s, "%d/%d/%d,%d:%d:%d%d", &yy, &MM, &dd, &hh, &mm, &ss, &tz) < 6)
    return false;

  struct tm t = {};
  t.tm_year = (yy < 70 ? yy + 100 : yy); // years since 1900
  t.tm_mon = MM - 1;
  t.tm_mday = dd;
  t.tm_hour = hh;
  t.tm_min = mm;
  t.tm_sec = ss;

  time_t local = mktime(&t);
  if (local == (time_t)-1) return false;

  // mktime interpreted the fields as local time with TZ unset (UTC), so
  // subtract the reported offset to land on true UTC.
  g_modem.epochAtSync_s = (uint32_t)(local - (time_t)tz * 900);
  g_modem.millisAtSync = millis();
  return true;
}

inline uint32_t modemEpochNow()
{
  if (g_modem.epochAtSync_s == 0) return 0;
  return g_modem.epochAtSync_s + (millis() - g_modem.millisAtSync) / 1000;
}

inline bool modemAttach()
{
  atOk("ATE0", 1000);
  atOk("AT+CMEE=2", 1000); // verbose errors, worth having in field logs

  String pin = atSend("AT+CPIN?", 5000);
  if (pin.indexOf("+CPIN: READY") < 0)
  {
    Serial.println(F("[MODEM] SIM not ready"));
    return false;
  }

  // Network mode: 2 = automatic, 13 = GSM only, 38 = LTE only,
  // 48 = any mode but LTE. Automatic lets the A7672S prefer LTE and fall
  // back to 2G, which is the point of choosing this part for a rural
  // pole-mounted site. Setting it explicitly matters because a board that
  // shipped pinned to LTE-only will never attach where there is no LTE,
  // and the symptom is indistinguishable from a dead SIM.
  atOk("AT+CNMP=2", 3000);

  Serial.println(F("[MODEM] waiting for registration"));
  bool reg = false;
  for (int i = 0; i < 30; i++)
  {
    if (modemIsRegistered()) { reg = true; break; }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  if (!reg)
  {
    Serial.println(F("[MODEM] registration timeout"));
    g_modem.registered = false;
    return false;
  }
  g_modem.registered = true;
  g_modem.rssi_dbm = modemParseCsq();
  modemReadRat();
  Serial.printf("[MODEM] registered on %s, RSSI %d dBm\n",
                g_modem.rat[0] ? g_modem.rat : "unknown", g_modem.rssi_dbm);
  if (modemOnSlowBearer())
    Serial.println(F("[MODEM] 2G bearer; upload cadence will be stretched"));

  String ops = atSend("AT+COPS?", 5000);
  int q1 = ops.indexOf('"');
  int q2 = ops.indexOf('"', q1 + 1);
  if (q1 >= 0 && q2 > q1)
  {
    String name = ops.substring(q1 + 1, q2);
    strncpy(g_modem.operatorName, name.c_str(), sizeof(g_modem.operatorName) - 1);
    g_modem.operatorName[sizeof(g_modem.operatorName) - 1] = '\0';
  }

  String cgd = "AT+CGDCONT=1,\"IP\",\"" + String(g_cal.apn) + "\"";
  atOk(cgd, 3000);
  atOk("AT+CGATT=1", 10000);

  bool up = false;
  for (int i = 0; i < 5; i++)
  {
    atSend("AT+CGACT=1,1", 15000);
    if (atSend("AT+CGACT?", 3000).indexOf("+CGACT: 1,1") >= 0) { up = true; break; }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
  if (!up)
  {
    Serial.println(F("[MODEM] PDP activation failed"));
    g_modem.dataUp = false;
    return false;
  }
  g_modem.dataUp = true;

  String addr = atSend("AT+CGPADDR=1", 3000);
  Serial.printf("[MODEM] %s", addr.c_str());

  if (modemSyncClock())
    Serial.printf("[MODEM] clock synced, epoch %lu\n", (unsigned long)modemEpochNow());
  else
    Serial.println(F("[MODEM] no network time; samples will carry uptime only"));

  return true;
}

// ---------------------------------------------------------------------
//  HTTP session
// ---------------------------------------------------------------------

inline bool modemHttpOpen()
{
  atSend("AT+HTTPTERM", 1000);
  vTaskDelay(pdMS_TO_TICKS(100));

  if (atSend("AT+HTTPINIT", 5000).indexOf("OK") < 0)
  {
    Serial.println(F("[HTTP] HTTPINIT failed"));
    g_modem.httpSession = false;
    return false;
  }

  // TLS. authmode 0 skips server certificate verification, which is what
  // the previous firmware did and what keeps this working without a CA
  // bundle on the device. It also means the uplink is encrypted but not
  // authenticated, so a man in the middle can impersonate the server.
  // Acceptable only because commands are additionally gated by the API
  // key; worth revisiting before the pilot carries live switching.
  atSend("AT+CSSLCFG=\"sslversion\",0,4", 1000);
  atSend("AT+CSSLCFG=\"authmode\",0,0", 1000);
  atSend("AT+CSSLCFG=\"ignorelocaltime\",0,1", 1000);
  atSend("AT+CSSLCFG=\"enableSNI\",0,1", 1000);

  atSend("AT+HTTPPARA=\"REDIR\",1", 500);
  atSend("AT+HTTPPARA=\"TIMEOUT\",60", 500);

  g_modem.httpSession = true;
  return true;
}

inline void modemHttpClose()
{
  atSend("AT+HTTPTERM", 1000);
  g_modem.httpSession = false;
}

inline int modemParseActionCode(const String &resp, int *bodyLen)
{
  int i = resp.indexOf("+HTTPACTION:");
  if (i < 0) return -1;
  int c1 = resp.indexOf(',', i + 12);
  if (c1 < 0) return -1;
  int c2 = resp.indexOf(',', c1 + 1);
  int code = resp.substring(c1 + 1, c2 > 0 ? c2 : resp.length()).toInt();
  if (bodyLen && c2 > 0)
  {
    int end = resp.indexOf('\r', c2 + 1);
    *bodyLen = resp.substring(c2 + 1, end > 0 ? end : resp.length()).toInt();
  }
  return code;
}

inline String modemHttpReadBody(int len)
{
  if (len <= 0) return String();
  if (len > 4096) len = 4096;

  String r = atSend("AT+HTTPREAD=0," + String(len), 10000, "\r\nOK\r\n");

  // Response framing: "+HTTPREAD: <n>\r\n<n bytes>\r\n+HTTPREAD: 0\r\nOK"
  int h = r.indexOf("+HTTPREAD: ");
  if (h < 0) return String();
  int nl = r.indexOf("\r\n", h);
  if (nl < 0) return String();

  int endMark = r.indexOf("\r\n+HTTPREAD: 0", nl + 2);
  int okMark = r.indexOf("\r\nOK\r\n", nl + 2);
  int cut = -1;
  if (endMark >= 0 && okMark >= 0) cut = endMark < okMark ? endMark : okMark;
  else if (endMark >= 0) cut = endMark;
  else if (okMark >= 0) cut = okMark;
  if (cut < 0) return String();

  return r.substring(nl + 2, cut);
}

// POST a JSON body. Returns the HTTP status code, or -1 on transport
// failure. Reopens the HTTP session once before giving up.
inline int modemHttpPost(const String &url, const String &body, String *responseOut)
{
  if (!g_modem.dataUp) return -1;

  for (int attempt = 0; attempt < 2; attempt++)
  {
    if (!g_modem.httpSession && !modemHttpOpen()) return -1;

    atSend("AT+HTTPPARA=\"CONTENT\",\"application/json\"", 500);
    if (atSend("AT+HTTPPARA=\"URL\",\"" + url + "\"", 1000).indexOf("OK") < 0)
    {
      modemHttpClose();
      continue;
    }

    modemFlushInput();
    ModemSerial.printf("AT+HTTPDATA=%u,10000\r\n", (unsigned)body.length());
    if (!atWaitPrompt(5000))
    {
      Serial.println(F("[HTTP] no data prompt"));
      modemHttpClose();
      continue;
    }

    ModemSerial.print(body);

    if (atCollect(10000).indexOf("OK") < 0)
    {
      Serial.println(F("[HTTP] body not acknowledged"));
      modemHttpClose();
      continue;
    }

    String act = atSend("AT+HTTPACTION=1", 60000, "+HTTPACTION:");
    int bodyLen = 0;
    int code = modemParseActionCode(act, &bodyLen);

    if (code < 0)
    {
      Serial.println(F("[HTTP] no HTTPACTION result"));
      modemHttpClose();
      continue;
    }

    if (responseOut && code >= 200 && code < 400)
      *responseOut = modemHttpReadBody(bodyLen);

    return code;
  }

  return -1;
}

inline int modemHttpGet(const String &url, String *responseOut)
{
  if (!g_modem.dataUp) return -1;

  for (int attempt = 0; attempt < 2; attempt++)
  {
    if (!g_modem.httpSession && !modemHttpOpen()) return -1;

    if (atSend("AT+HTTPPARA=\"URL\",\"" + url + "\"", 1000).indexOf("OK") < 0)
    {
      modemHttpClose();
      continue;
    }

    String act = atSend("AT+HTTPACTION=0", 45000, "+HTTPACTION:");
    int bodyLen = 0;
    int code = modemParseActionCode(act, &bodyLen);

    if (code < 0)
    {
      modemHttpClose();
      continue;
    }

    if (responseOut && code >= 200 && code < 400)
      *responseOut = modemHttpReadBody(bodyLen);

    return code;
  }

  return -1;
}

// ---------------------------------------------------------------------
//  Streaming GET
//
//  For bodies too large to hold in a String. The modem answers
//  AT+HTTPREAD with segmented framing:
//
//      +HTTPREAD: <n>\r\n<n bytes><...>+HTTPREAD: 0\r\nOK\r\n
//
//  Each segment is handed straight to the sink, so the caller never
//  needs more RAM than its own buffer. Used by the OTA downloader,
//  which hashes and flashes as the bytes arrive.
// ---------------------------------------------------------------------

typedef bool (*HttpSink)(const uint8_t *data, size_t len, void *ctx);

inline bool modemHttpStreamBody(size_t bodyLen, HttpSink sink, void *ctx,
                                uint32_t stallTimeoutMs = 30000)
{
  modemFlushInput();
  ModemSerial.printf("AT+HTTPREAD=0,%u\r\n", (unsigned)bodyLen);

  static const char prefix[] = "+HTTPREAD: ";
  const size_t prefixLen = sizeof(prefix) - 1;

  uint8_t buf[512];
  size_t matched = 0;
  size_t segRemaining = 0;
  size_t delivered = 0;
  uint32_t lastActivity = millis();

  while (delivered < bodyLen)
  {
    if (millis() - lastActivity > stallTimeoutMs)
    {
      Serial.printf("[HTTP] stream stalled at %u/%u bytes\n", (unsigned)delivered,
                    (unsigned)bodyLen);
      return false;
    }

    if (segRemaining > 0)
    {
      size_t want = segRemaining < sizeof(buf) ? segRemaining : sizeof(buf);
      size_t got = ModemSerial.readBytes(buf, want);
      if (got > 0)
      {
        lastActivity = millis();
        if (!sink(buf, got, ctx)) return false;
        segRemaining -= got;
        delivered += got;
      }
      else
      {
        vTaskDelay(pdMS_TO_TICKS(2));
      }
      continue;
    }

    // Scan for the next segment header.
    if (!ModemSerial.available())
    {
      vTaskDelay(pdMS_TO_TICKS(2));
      continue;
    }

    char c = (char)ModemSerial.read();
    lastActivity = millis();

    if (c == prefix[matched])
    {
      if (++matched < prefixLen) continue;
      matched = 0;

      // Read the decimal length up to the newline.
      String lenStr;
      uint32_t lineDeadline = millis() + 5000;
      bool sawNewline = false;
      while (millis() < lineDeadline)
      {
        if (!ModemSerial.available())
        {
          vTaskDelay(pdMS_TO_TICKS(2));
          continue;
        }
        char d = (char)ModemSerial.read();
        lastActivity = millis();
        if (d == '\n') { sawNewline = true; break; }
        if (d != '\r') lenStr += d;
      }
      if (!sawNewline) return false;

      lenStr.trim();
      int comma = lenStr.indexOf(',');
      if (comma >= 0) lenStr = lenStr.substring(0, comma);

      // A non-numeric length means the framing is lost; bailing out beats
      // flashing whatever happens to come next.
      if (lenStr.isEmpty()) return false;
      for (size_t i = 0; i < lenStr.length(); i++)
        if (!isDigit(lenStr[i])) return false;

      size_t segLen = (size_t)lenStr.toInt();
      if (segLen == 0) break; // terminator
      segRemaining = segLen;
    }
    else
    {
      matched = (c == prefix[0]) ? 1 : 0;
    }
  }

  atCollect(3000); // trailing OK
  return delivered == bodyLen;
}

// GET a URL and stream its body through sink. Returns the HTTP status
// code, or -1 on transport failure.
inline int modemHttpGetStream(const String &url, HttpSink sink, void *ctx,
                              size_t *bodyLenOut = nullptr)
{
  if (!g_modem.dataUp) return -1;
  if (!g_modem.httpSession && !modemHttpOpen()) return -1;

  if (atSend("AT+HTTPPARA=\"URL\",\"" + url + "\"", 2000).indexOf("OK") < 0)
  {
    modemHttpClose();
    return -1;
  }

  String act = atSend("AT+HTTPACTION=0", 120000, "+HTTPACTION:");
  int bodyLen = 0;
  int code = modemParseActionCode(act, &bodyLen);
  if (code < 0)
  {
    modemHttpClose();
    return -1;
  }
  if (bodyLenOut) *bodyLenOut = (size_t)bodyLen;

  // Non-2xx bodies are error JSON; let the caller read them the normal way.
  if (code < 200 || code >= 300) return code;
  if (bodyLen <= 0) return code;

  return modemHttpStreamBody((size_t)bodyLen, sink, ctx) ? code : -1;
}

inline bool modemLinkHealthy()
{
  return g_modem.powered && g_modem.registered && g_modem.dataUp;
}
