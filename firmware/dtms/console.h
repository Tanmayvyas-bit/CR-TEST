#pragma once

#include <Arduino.h>
#include "config.h"
#include "calibration.h"
#include "pzem_bus.h"
#include "modem_a7672s.h"
#include "telemetry.h"
#include "ota.h"

// =====================================================================
//  Serial commissioning console
//
//  Line based rather than the previous single-keystroke scheme, because
//  CT ratios, turns counts, gain trims and the APN all need arguments.
//  Everything set here persists to NVS on "save", so a unit can be
//  recalibrated or moved to a different CT in the field without a
//  reflash.
// =====================================================================

extern TransformerSample g_latest;
extern String g_deviceId;
extern volatile bool g_otaRequested;

inline void consoleHelp()
{
  Serial.println();
  Serial.println(F("==================== DTMS CONSOLE ===================="));
  Serial.println(F("  s                       status"));
  Serial.println(F("  cal                     show CT calibration + headroom"));
  Serial.println(F("  ct <ch> <pri> <sec> <t> set CT, e.g. 'ct n 500 5 10'"));
  Serial.println(F("  gain <ch> <g>           gain trim, e.g. 'gain r 1.004'"));
  Serial.println(F("  addr <1-4>              program the ONE connected PZEM"));
  Serial.println(F("  zero <ch|all>           reset energy accumulator"));
  Serial.println(F("  apn <name>              set APN"));
  Serial.println(F("  interval <ms>           upload interval"));
  Serial.println(F("  save                    persist settings to NVS"));
  Serial.println(F("  at <command>            raw AT passthrough"));
  Serial.println(F("  ota                     check for firmware now"));
  Serial.println(F("  ota clear               clear the failed-version lockout"));
  Serial.println(F("  reset                   reboot"));
  Serial.println(F("  h                       this help"));
  Serial.println(F("  ch = r | y | b | n"));
  Serial.println(F("======================================================"));
}

inline int8_t parseChannel(const String &t)
{
  String s = t;
  s.toLowerCase();
  if (s == "r") return CH_R;
  if (s == "y") return CH_Y;
  if (s == "b") return CH_B;
  if (s == "n") return CH_N;
  return -1;
}

inline void consoleStatus()
{
  Serial.println();
  Serial.println(F("======================= STATUS ======================="));
  Serial.printf("Device      : %s\n", g_deviceId.c_str());
  Serial.printf("Firmware    : %s (%s)\n", DTMS_FW_VERSION, DTMS_FW_CHANNEL);
  Serial.printf("Uptime      : %lu s\n", (unsigned long)(millis() / 1000));
  Serial.printf("Free heap   : %u bytes\n", (unsigned)ESP.getFreeHeap());
  Serial.println();
  Serial.printf("Modem       : powered=%d registered=%d data=%d http=%d\n",
                g_modem.powered, g_modem.registered, g_modem.dataUp,
                g_modem.httpSession);
  Serial.printf("Operator    : %s  RSSI %d dBm\n",
                g_modem.operatorName[0] ? g_modem.operatorName : "-",
                g_modem.rssi_dbm);
  Serial.printf("Bearer      : %s%s\n", g_modem.rat[0] ? g_modem.rat : "-",
                modemOnSlowBearer() ? "  (2G, upload cadence stretched)" : "");
  uint32_t ep = modemEpochNow();
  Serial.printf("Network time: %s\n", ep ? String(ep).c_str() : "not synced");
  Serial.printf("Spool       : %u queued, %lu dropped\n",
                (unsigned)g_spool.count(), (unsigned long)g_spool.dropped());
  Serial.println();
  Serial.println(F("ch    V        A         W       kWh     Hz     pf    ok  fail%"));

  for (uint8_t i = 0; i < CH_COUNT; i++)
  {
    const ChannelReading &r = g_latest.ch[i];
    Serial.printf(" %s %7.1f %8.2f %9.1f %8.2f %6.2f %6.3f   %d  %5.1f\n",
                  channelName(i), r.voltage, r.current, r.power, r.energy,
                  r.frequency, r.pf, r.valid ? 1 : 0,
                  100.0f * pzemFailureRate(i));
  }

  float exp_n = sampleExpectedNeutral(g_latest);
  float div = neutralDivergence(g_latest);
  Serial.println();
  Serial.printf("Neutral     : measured %.2f A, expected %.2f A from phases, "
                "divergence %.2f A\n",
                g_latest.ch[CH_N].current, exp_n, div);

  if (g_latest.complete && exp_n > 5.0f && div > 0.5f * exp_n)
    Serial.println(F("WARNING  measured neutral disagrees with the phase currents by "
                     ">50%. Check the neutral CT: polarity, open secondary, wrong "
                     "channel, or wrong ratio."));

  Serial.println(F("======================================================"));
}

inline void consoleLine(const String &line)
{
  String s = line;
  s.trim();
  if (s.isEmpty()) return;

  // Split into at most five whitespace-separated tokens.
  String tok[5];
  uint8_t n = 0;
  int i = 0;
  while (i < (int)s.length() && n < 5)
  {
    while (i < (int)s.length() && isspace(s[i])) i++;
    int start = i;
    while (i < (int)s.length() && !isspace(s[i])) i++;
    if (i > start) tok[n++] = s.substring(start, i);
  }
  if (n == 0) return;

  String cmd = tok[0];
  cmd.toLowerCase();

  if (cmd == "h" || cmd == "help")
  {
    consoleHelp();
  }
  else if (cmd == "s" || cmd == "status")
  {
    consoleStatus();
  }
  else if (cmd == "cal")
  {
    calReport();
  }
  else if (cmd == "ct")
  {
    if (n < 5) { Serial.println(F("usage: ct <ch> <primary> <secondary> <turns>")); return; }
    int8_t ch = parseChannel(tok[1]);
    if (ch < 0) { Serial.println(F("bad channel")); return; }

    float pri = tok[2].toFloat(), sec = tok[3].toFloat(), turns = tok[4].toFloat();
    if (!(pri > 0) || !(sec > 0) || !(turns > 0))
    {
      Serial.println(F("primary, secondary and turns must all be > 0"));
      return;
    }

    g_cal.ch[ch].ct_primary = pri;
    g_cal.ch[ch].ct_secondary = sec;
    g_cal.ch[ch].turns = turns;
    Serial.printf("%s: %.0f/%.0f CT, %.0f turns, scale %.3f\n",
                  channelName(ch), pri, sec, turns, channelScale(g_cal.ch[ch]));
    Serial.println(F("run 'save' to persist"));
  }
  else if (cmd == "gain")
  {
    if (n < 3) { Serial.println(F("usage: gain <ch> <value>")); return; }
    int8_t ch = parseChannel(tok[1]);
    float g = tok[2].toFloat();
    if (ch < 0 || !(g > 0.5f) || !(g < 2.0f))
    {
      Serial.println(F("channel must be r/y/b/n and gain within 0.5..2.0"));
      return;
    }
    g_cal.ch[ch].gain = g;
    Serial.printf("%s gain = %.4f, scale %.3f\n", channelName(ch), g,
                  channelScale(g_cal.ch[ch]));
    Serial.println(F("run 'save' to persist"));
  }
  else if (cmd == "addr")
  {
    if (n < 2) { Serial.println(F("usage: addr <1-4>")); return; }
    int a = tok[1].toInt();
    if (a < 1 || a > 4) { Serial.println(F("address must be 1..4")); return; }

    Serial.println(F("Connect exactly ONE meter to the bus before doing this."));
    Serial.printf("Programming connected meter to 0x%02X...\n", a);
    Serial.println(pzemSetAddress((uint8_t)a)
                       ? F("OK. Label the meter, then connect the next one.")
                       : F("FAILED. Check RX/TX, mains power, and that only one "
                           "meter is on the bus."));
  }
  else if (cmd == "zero")
  {
    if (n < 2) { Serial.println(F("usage: zero <r|y|b|n|all>")); return; }
    String w = tok[1];
    w.toLowerCase();
    if (w == "all")
    {
      for (uint8_t c = 0; c < CH_COUNT; c++)
        Serial.printf("%s: %s\n", channelName(c),
                      pzemResetEnergy(c) ? "reset" : "failed");
    }
    else
    {
      int8_t ch = parseChannel(w);
      if (ch < 0) { Serial.println(F("bad channel")); return; }
      Serial.println(pzemResetEnergy(ch) ? F("reset") : F("failed"));
    }
  }
  else if (cmd == "apn")
  {
    if (n < 2) { Serial.printf("apn = %s\n", g_cal.apn); return; }
    strncpy(g_cal.apn, tok[1].c_str(), sizeof(g_cal.apn) - 1);
    g_cal.apn[sizeof(g_cal.apn) - 1] = '\0';
    Serial.printf("apn = %s (save, then reset to apply)\n", g_cal.apn);
  }
  else if (cmd == "interval")
  {
    if (n < 2) { Serial.printf("interval = %lu ms\n", (unsigned long)g_cal.upload_interval_ms); return; }
    long v = tok[1].toInt();
    if (v < 1000) { Serial.println(F("minimum 1000 ms")); return; }
    g_cal.upload_interval_ms = (uint32_t)v;
    Serial.printf("interval = %ld ms\n", v);
    Serial.println(F("run 'save' to persist"));
  }
  else if (cmd == "save")
  {
    calSave();
    Serial.println(F("saved to NVS"));
  }
  else if (cmd == "ota")
  {
    OtaState st;
    otaStateLoad(st);

    if (n >= 2 && tok[1] == "clear")
    {
      st.failedVersion[0] = '\0';
      st.failedCount = 0;
      otaStateSave(st);
      Serial.println(F("failed-version lockout cleared"));
      return;
    }

    Serial.printf("status    : %s\n", otaStatus().c_str());
    Serial.printf("running   : %s\n", DTMS_FW_VERSION);
    Serial.printf("probation : %s\n",
                  st.pendingVersion[0] ? st.pendingVersion : "none");
    if (st.pendingVersion[0])
      Serial.printf("boots     : %u/%u\n", st.bootCount, OTA_MAX_BOOT_ATTEMPTS);
    Serial.printf("locked out: %s", st.failedVersion[0] ? st.failedVersion : "none");
    if (st.failedVersion[0])
      Serial.printf(" (%u/%u failures)", st.failedCount,
                    OTA_MAX_ATTEMPTS_PER_VERSION);
    Serial.println();

    if (otaBusy()) { Serial.println(F("already running")); return; }
    if (!modemLinkHealthy()) { Serial.println(F("link down")); return; }

    g_otaRequested = true;
    Serial.println(F("check queued; the comms task will run it"));
  }
  else if (cmd == "at")
  {
    if (n < 2) { Serial.println(F("usage: at <command>")); return; }
    int sp = s.indexOf(' ');
    String raw = s.substring(sp + 1);
    Serial.printf(">> %s\n", raw.c_str());
    Serial.println(atSend(raw, 5000));
  }
  else if (cmd == "reset")
  {
    Serial.println(F("rebooting"));
    g_spool.persist();
    delay(200);
    ESP.restart();
  }
  else
  {
    Serial.printf("unknown command '%s' -- try 'h'\n", cmd.c_str());
  }
}

inline void consolePoll()
{
  static String buf;

  while (Serial.available())
  {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n')
    {
      consoleLine(buf);
      buf = "";
    }
    else if (buf.length() < 120)
    {
      buf += c;
    }
  }
}
