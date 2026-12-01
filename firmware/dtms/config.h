#pragma once

// =====================================================================
//  DTMS v3 — build and hardware configuration
//
//  Target hardware:
//    ESP32 (dual core)
//    4x PZEM-004T v3.0 (100 A variant) on one addressed Modbus-RTU bus
//    4x 500/5 A industrial CT feeding the PZEM clamps
//    SIMCom A7672S, LTE Cat 1 + 2G (ASR1603, A76XX AT command set)
//    Optional 20x4 I2C character LCD
//
//  Everything that can differ between units lives in NVS, not here.
//  See calibration.h. This file holds only pin assignment and timing.
// =====================================================================

#define DTMS_FW_VERSION "3.0.0"
#define DTMS_FW_CHANNEL "stable"

// ---------------------------------------------------------------------
//  PZEM Modbus bus (UART2)
//
//  All four meters share one TTL bus. They are distinguished by Modbus
//  slave address, commissioned once per meter with the serial console
//  (see console.h, "addr" command). Addresses must be programmed with a
//  single meter on the bus at a time.
// ---------------------------------------------------------------------
#define PZEM_UART_NUM 2
#define PZEM_RX_PIN 16
#define PZEM_TX_PIN 17
#define PZEM_BAUD 9600

#define PZEM_ADDR_R 0x01
#define PZEM_ADDR_Y 0x02
#define PZEM_ADDR_B 0x03
#define PZEM_ADDR_N 0x04

// ---------------------------------------------------------------------
//  A7672S modem (UART1)
//
//  LTE-FDD / GSM / GPRS / EDGE. The firmware sets AT+CNMP=2 (automatic)
//  so the module prefers LTE and falls back to 2G, which is the reason
//  for choosing this part: a pole-mounted unit on a rural distribution
//  transformer cannot be relied on to have LTE coverage.
//
//  PWRKEY must be wired. Without it the firmware cannot recover a hung
//  modem without a full power cycle of the enclosure, which is the most
//  common field failure on a pole-mounted unit.
//
//  PWRKEY is active low through an NPN/MOSFET on most carrier boards:
//  drive the GPIO high to pull PWRKEY down. Set MODEM_PWRKEY_ACTIVE_HIGH
//  to 0 if your board drives PWRKEY directly.
// ---------------------------------------------------------------------
#define MODEM_UART_NUM 1
#define MODEM_RX_PIN 27 // ESP32 RX  <- modem TX
#define MODEM_TX_PIN 26 // ESP32 TX  -> modem RX
#define MODEM_PWRKEY_PIN 4
#define MODEM_PWRKEY_ACTIVE_HIGH 1
#define MODEM_PWRKEY_PULSE_MS 1200 // A7672S: >1 s pulse to toggle power
#define MODEM_BOOT_WAIT_MS 12000   // time from PWRKEY release to AT response

// A7672S boots at 115200. The previous A7677S firmware raised the link to
// 921600 via AT+IPREX to speed up OTA downloads. That is retained but is now
// opt-in, because a marginal UART at 921600 corrupts AT parsing in ways that
// look like network faults.
#define MODEM_BAUD_DEFAULT 115200
#define MODEM_BAUD_FAST 921600
#define MODEM_USE_FAST_BAUD 0

#define MODEM_RX_BUFFER 8192

// ---------------------------------------------------------------------
//  Optional LCD
// ---------------------------------------------------------------------
#define DTMS_HAS_LCD 1
#define LCD_I2C_ADDR 0x27
#define LCD_COLS 20
#define LCD_ROWS 4
#define LCD_SDA_PIN 21
#define LCD_SCL_PIN 22

// ---------------------------------------------------------------------
//  Timing
//
//  The previous firmware ran with SEND_INTERVAL_MS = 0, so it uploaded as
//  fast as the modem could complete a round trip. Measured on the captured
//  dataset that worked out to one POST every 2.49 s, about 34,700 per day
//  per device. Sampling stays fast; uploading is now batched and rate
//  limited, which is what the cellular plan and the server both need.
// ---------------------------------------------------------------------
#define SAMPLE_INTERVAL_MS 1000   // local measurement cadence
#define UPLOAD_INTERVAL_MS 15000  // nominal upload cadence
#define UPLOAD_BATCH_MAX 12       // samples per POST
#define COMMAND_POLL_INTERVAL_MS 30000
#define HEARTBEAT_INTERVAL_MS 300000
#define MODEM_RETRY_INTERVAL_MS 30000

// OTA is pushed over the command channel, which is already polled every
// COMMAND_POLL_INTERVAL_MS. This is only a backstop for a device that
// missed its command. The old firmware polled /firmware/check every
// 60 s: 1,440 POSTs per device per day purely to be told there is
// nothing to do, on a metered SIM, across the whole fleet.
#define OTA_CHECK_INTERVAL_MS 86400000UL // 24 h

// Upload immediately, ignoring UPLOAD_INTERVAL_MS, when the measured
// neutral current crosses this threshold. Keeps the balancing loop
// responsive during the events that matter without paying for a fast
// cadence around the clock.
#define FAST_UPLOAD_NEUTRAL_A 60.0f

// The A7672S falls back to GSM/GPRS where there is no LTE, which is the
// reason for choosing it. A TLS handshake plus a 600 byte POST does not
// fit in the LTE cadence on a 2G bearer, so stretch the interval by this
// factor rather than accumulating timeouts.
#define SLOW_BEARER_INTERVAL_FACTOR 4

// ---------------------------------------------------------------------
//  Store and forward
//
//  Samples taken while the modem is down are spooled to flash and sent
//  when the link returns. Without this, every cellular outage is a hole
//  in the training data for the optimisation engine, and the holes are
//  not randomly distributed: they correlate with weather and with load.
//
//  The spool is filled at the upload cadence, not the sample cadence, so
//  it drains UPLOAD_BATCH_MAX times faster than it fills. At 40 bytes a
//  record, 1024 deep costs 40 KB of RAM and covers just over four hours
//  of outage at a 15 s cadence.
// ---------------------------------------------------------------------
#define SPOOL_CAPACITY 1024
#define SPOOL_PATH "/spool.bin"
#define SPOOL_FLUSH_EVERY 32 // persist to flash every N enqueues

// ---------------------------------------------------------------------
//  Watchdog
// ---------------------------------------------------------------------
#define WDT_TIMEOUT_S 30

// ---------------------------------------------------------------------
//  Task layout. Sampling is pinned to core 1 and never blocks on the
//  network; the modem owns core 0 and may block freely.
// ---------------------------------------------------------------------
#define SAMPLER_CORE 1
#define SAMPLER_STACK 4096
#define SAMPLER_PRIORITY 3

#define COMMS_CORE 0
#define COMMS_STACK 12288
#define COMMS_PRIORITY 2
