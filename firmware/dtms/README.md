# DTMS v3 firmware

Transformer-level sensing node for the DPS phase-balancing system.
ESP32, four PZEM-004T v3.0 (100 A) meters on 500/5 CTs, SIMCom A7672S
(LTE Cat 1 + 2G, no GNSS).

Replaces `main_master/main_master.ino` + `include/`, which targeted the
A7677S modem and 200/5 CTs. Both modems are A76XX-family parts on the ASR1603
platform sharing one AT command manual, so the HTTP and TLS sequences carried
over unchanged. The old sketch is left in place so a unit can be reflashed
back to it.

---

## ⚠ Before you wire anything

**A 500/5 CT secondary must never be left open-circuited while the primary is
energised.** An open secondary on a loaded CT develops hundreds of volts
across the terminals, which will destroy the CT and can kill the person
holding it. Fit a shorting link or test block on every CT secondary and keep
it shorted until the circuit is complete.

The PZEM's own split-core clamp is non-invasive, so the 5 A secondary stays a
closed loop: short the secondary on itself and route one leg of that loop
through the PZEM clamp. The clamp reads the loop current without breaking it.

The PZEM screw terminals carry live mains. Wire them de-energised.

---

## The CT headroom problem

This is the one decision that determines whether the system can do its job,
so it is worth being explicit about.

A PZEM-004T-100A measures 0–100 A with 0.001 A resolution, a 0.02 A starting
current and 0.5% accuracy
([datasheet](https://www.donskytech.com/wp-content/uploads/2025/01/PZEM-004T-V3.0-Datasheet-User-Manual.pdf)).
A 500/5 CT turns 500 A of primary current into 5 A at the secondary. Pass that
secondary once through the clamp and the transformer's entire working range
maps onto the bottom 5% of the sensor.

On the three phases that is tolerable. On neutral it is not. The 49-hour
capture in `substation_1_data (6).csv` has a neutral current averaging
**31.8 A** and peaking at **72.3 A**. Through a 1-turn 500/5 chain:

| | 1 turn | 10 turns |
|---|---|---|
| Scale factor | 100 | 10 |
| 32 A neutral reads as | 0.32 A | 3.18 A |
| Share of PZEM range | 0.32% | 3.2% |
| Primary resolution | 0.1 A | 0.01 A |
| Dead band (below this, reads 0) | 2.0 A | 0.2 A |
| 500 A primary reads as | 5 A | 50 A |

Neutral current is the quantity this entire system exists to minimise. It is
the one channel that cannot be measured in the bottom fraction of a percent
of the sensor's range.

**Fix: pass the CT secondary through the PZEM clamp 10 times** instead of
once. Ten turns keeps 500 A of primary inside the meter's range with 2x
headroom, and improves primary-side resolution tenfold. Alternatively fit a
lower-ratio CT (100/5 or 150/5) on neutral, which the firmware supports
because ratios are per-channel.

Whatever you choose, tell the firmware:

```
ct n 500 5 10      # neutral: 500/5 CT, 10 turns through the clamp
ct r 500 5 1       # phases: 500/5 CT, 1 turn
save
cal                # prints the resulting headroom and warns if it is poor
```

`cal` refuses to stay quiet about a chain that cannot resolve the currents
the site will see.

---

## Wiring

### PZEM Modbus bus (UART2)

All four meters share one TTL bus and are told apart by Modbus address.

| Signal | ESP32 | Notes |
|---|---|---|
| PZEM TX → ESP32 RX | GPIO16 | all four meters in parallel |
| ESP32 TX → PZEM RX | GPIO17 | all four meters in parallel |

The PZEM drives its TX line actively rather than open-drain. With four
transmitters on one net, put a **1 kΩ series resistor at each meter's TX pin**
as insurance against contention during a malformed frame.

| Channel | Address | Voltage sense | Current |
|---|---|---|---|
| R | 0x01 | R–N | R phase CT |
| Y | 0x02 | Y–N | Y phase CT |
| B | 0x03 | B–N | B phase CT |
| N | 0x04 | **R–N** (see below) | neutral CT |

**The neutral meter needs a voltage reference.** It has no voltage of its own,
so its voltage terminals go across a phase (R by convention) purely so the
meter can power up and communicate. Its voltage, power, energy and power
factor readings are therefore meaningless and the firmware reports them as
zero rather than as a plausible-looking lie. Only its current is used.

This is also the bug that made the old firmware unsafe for this role:

```c
// include/pzem_slave.h — old behaviour
data.voltage = safeValue(meter.voltage());
if (data.voltage <= 0) {
    data.voltage = data.current = ... = 0;   // throws away neutral current
    return;
}
```

If the reference phase sagged or was never fitted, neutral current read a
clean, plausible zero. v3 gates channel validity on whether the Modbus
transaction succeeded (the library returns `NAN` when it fails), not on the
magnitude of the voltage.

### A7672S modem (UART1)

| Signal | ESP32 |
|---|---|
| modem TX → ESP32 RX | GPIO27 |
| ESP32 TX → modem RX | GPIO26 |
| PWRKEY | GPIO4 |

**PWRKEY must be wired.** The old firmware assumed the modem was already
powered and had no way to recover a wedged radio short of cutting power to the
enclosure, which on a pole-mounted unit means a truck. v3 pulses PWRKEY to
power the modem on, and power-cycles it after three consecutive attach
failures.

Most carrier boards invert PWRKEY through a transistor, so driving the GPIO
high pulls PWRKEY down. If your board drives PWRKEY directly, set
`MODEM_PWRKEY_ACTIVE_HIGH 0` in `config.h`.

**2G fallback is configured deliberately.** The A7672S supports
[LTE-FDD / GSM / GPRS / EDGE](https://www.engineersgarage.com/a7672-4g-modem-at-command-testing/),
and the firmware sets `AT+CNMP=2` (automatic) so it prefers LTE and falls back
to 2G. This is the reason for choosing this part over an LTE-only module: a
pole-mounted unit on a rural distribution transformer cannot be relied on to
have LTE coverage, and an LTE-only module at such a site just goes dark.

Setting the mode explicitly matters because a board that shipped pinned to
LTE-only (`CNMP=38`) will never attach where there is no LTE, and the symptom
is indistinguishable from a dead SIM. The
[mode values](https://www.waveshare.com/wiki/Template:SIMCOM%E6%A8%A1%E7%BB%84%E5%B8%B8%E8%A7%81AT%E6%8C%87%E4%BB%A4%E8%AF%B4%E6%98%8E)
are 2 automatic, 13 GSM only, 38 LTE only, 48 any mode but LTE.

The bearer actually in use is read back with `AT+CPSI` and reported in the
heartbeat as `rat`, and shown by the console's `s` command. When it is 2G the
upload interval is multiplied by `SLOW_BEARER_INTERVAL_FACTOR` (default 4),
because a TLS handshake plus a 600-byte POST does not fit in the LTE cadence
over GPRS. Without that, a unit on 2G accumulates timeouts and spools records
it can never catch up on.

### LCD (optional, I2C)

SDA GPIO21, SCL GPIO22, address 0x27. Set `DTMS_HAS_LCD 0` to omit.

---

## Commissioning

1. **Program the meter addresses.** Connect **one** PZEM at a time, mains
   powered, then `addr 1` for R, `addr 2` for Y, `addr 3` for B, `addr 4` for
   neutral. Label each meter as you go. With more than one meter on the bus
   they will all take the same address and none of them will be reachable
   individually.
2. **Set the CT ratios and turns** per channel, then `save`.
3. **Check headroom** with `cal`. Resolve any warning before going further.
4. **Set the APN** if it is not Airtel: `apn <name>`, `save`, `reset`.
5. **Verify the measurement chain** with `s`. The status dump compares
   measured neutral current against the value implied by the three phase
   currents and warns when they disagree by more than 50%. A sustained
   divergence means a CT is reversed, open, on the wrong channel, or scaled
   with the wrong ratio. Catching that on the bench is much cheaper than
   catching it from the uplink.
6. **Trim the gains** against a reference clamp meter if you need better than
   CT-class accuracy: `gain r 1.004`, `save`.

### Console

| Command | Effect |
|---|---|
| `s` | status: all channels, modem, spool, neutral cross-check |
| `cal` | CT calibration and measurement headroom |
| `ct <ch> <pri> <sec> <turns>` | set a channel's CT chain |
| `gain <ch> <g>` | gain trim, 0.5–2.0 |
| `addr <1-4>` | program the one connected meter's Modbus address |
| `zero <ch\|all>` | reset an energy accumulator |
| `apn <name>` | set APN |
| `interval <ms>` | upload cadence |
| `save` | persist to NVS |
| `at <command>` | raw AT passthrough to the modem |
| `reset` | reboot |

`ch` is `r`, `y`, `b` or `n`.

---

## Architecture

Two FreeRTOS tasks on separate cores:

- **core 1 — `samplerTask`** reads all four meters back to back every second
  and publishes the snapshot. Never touches the network.
- **core 0 — `commsTask`** owns the modem and may block freely.

The old firmware ran its HTTP POST inline in `loop()` with a 60 second action
timeout, so a slow upload stalled measurement, the display and the console
together. It also ran with `SEND_INTERVAL_MS = 0`, uploading as fast as the
modem could complete a round trip: the captured dataset works out to one POST
every 2.49 s, about 34,700 per day per device. v3 samples at 1 s and uploads
on a 15 s cadence (stretched 4x on a 2G bearer), with an immediate upload when
neutral current crosses `FAST_UPLOAD_NEUTRAL_A` so the balancing loop stays
responsive during the events that actually matter.

### Store and forward

Samples are spooled to a 1024-deep ring (40 KB RAM, backed by LittleFS) when
the link is down and drained oldest-first when it returns. The spool is filled
at the upload cadence rather than the sample cadence, so it drains
`UPLOAD_BATCH_MAX` times faster than it fills.

Without this, every cellular outage becomes a gap in the history the
optimisation engine learns from, and the gaps are not randomly distributed:
they correlate with weather and with load.

### Wire format

Unchanged from v2 for the existing `/api/data` handler. Three fields are added
that the current backend will ignore:

| Field | Why |
|---|---|
| `ts` | device UTC timestamp from `AT+CCLK`. A sample that arrives after an outage is otherwise indistinguishable from a live one, which is the whole point of the spool. |
| `i_n_exp` | neutral current implied by the three phase currents. Lets the server spot a miswired or mis-scaled neutral CT without a site visit. |
| `flags` | per-channel validity, saturation, clock sync state. |

The heartbeat gains `rat`, the radio access technology in use. A unit that has
quietly fallen back to GPRS behaves very differently from one on LTE, and the
server should be able to tell them apart before it starts reasoning about why
a particular transformer's data is sparse.

### Plausibility gate

Readings are range-checked on the device before they are ever uploaded.
Validating the 71,478-row capture against the same limits rejects 5 rows: four
with impossible voltages and one reporting a neutral current of
**86,815,720 A**. That is a rounding error in a dataset this size, and it is
also exactly the kind of value that makes a controller operate contactors for
no reason.

---

## Tests

The arithmetic between a PZEM register and the JSON on the wire lives in three
Arduino-free headers — `measurement.h`, `ct_scale.h`, `wire_format.h` — so it
can be tested on a host. A bug in any of them is invisible in the field:
readings stay plausible and stay wrong.

```
cd firmware/test && make
```

68 checks, including the quantisation round trip and the neutral-current model
run against all 71,473 clean rows of the real capture:

```
loaded 71473 clean rows, gate rejected 5
quantisation: max current err 0.0050 A, mean 0.0000002 A
neutral model: MAE 3.65 A, bias +1.98 A, RMSE 4.59 A
```

The firmware's own `expectedNeutralCurrent()` predicts measured neutral
current on this feeder to a mean absolute error of 3.65 A with a +1.98 A bias.
Those bounds are asserted as regression guards.

### Neutral current is a phasor sum

```
I_N = sqrt(Ir² + Iy² + Ib² − Ir·Iy − Iy·Ib − Ib·Ir)
    = 2.121 · σ(Ir, Iy, Ib)
```

Minimising neutral current and equalising the three phase currents are the
same objective. This matters for the server as much as for the firmware: it
makes the optimiser a 3-way partitioning problem over pole-level load blocks,
with a closed-form objective rather than a learned one.

The residual the formula cannot explain — that +1.98 A bias, plus power-factor
spread across phases and triplen harmonics that add in the neutral rather than
cancelling — is what the cloud engine should learn. Not the objective itself.

---

## Not done yet

**OTA.** `include/ota.h` has a working segmented `AT+HTTPREAD` streaming
download, but it calls into `include/simcom_gsm.h`. Running two modem drivers
side by side is how you get a bricked unit on a pole, so it is deliberately
left out of this build; the `ota` command logs and does nothing. Porting it
onto `modem_a7672s.h` should come before any field deployment, because
without it every firmware change is a site visit.

**TLS is encrypted but not authenticated.** `AT+CSSLCFG="authmode",0,0` skips
server certificate verification, carried over from v2, which is what keeps
this working without a CA bundle on the device. A man in the middle can
impersonate the server. Commands are additionally gated by the API key, so
this is acceptable for a monitoring pilot — but it must be fixed before the
engine is allowed to command live phase switching, since at that point a
forged command operates real contactors.

**Not compile-verified.** The sandbox this was written in has no network
access, so the ESP32 toolchain could not be installed. The host-testable core
is verified; the Arduino-dependent files are reviewed but unbuilt. Expect to
fix small things on the first `arduino-cli compile`.

### Dependencies

```
arduino-cli core install esp32:esp32
arduino-cli lib install "PZEM004Tv30" "LiquidCrystal I2C"
arduino-cli compile --fqbn esp32:esp32:esp32 firmware/dtms
```
