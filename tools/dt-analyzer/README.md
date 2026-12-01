# DT imbalance analyzer

A local command-line tool that reads logged DT telemetry and tells you which
distribution transformer is running out of balance, when it happens, and how
much load would need to move between phases to fix it.

It produces 24-hour and day-wise graphs that overlay the R, Y and B phases so
the imbalance is visible, plus a table of the exact time slots where it occurs.

Nothing is uploaded anywhere; everything runs on your machine against your own
files.

---

## Install

Requires Python 3.10 or newer.

```bash
cd tools/dt-analyzer
python -m venv .venv

# Windows
.venv\Scripts\activate
# macOS / Linux
source .venv/bin/activate

pip install -r requirements.txt
```

## Run

```bash
# one file
python dt_analyze.py "DT data.xlsx"

# several files, or a whole folder of exports
python dt_analyze.py exports/

# mix and match, with a custom output folder
python dt_analyze.py dt1.csv dt2.csv "DT data.xlsx" -o reports
```

Every worksheet in an Excel workbook is treated as a separate DT, so a
five-sheet workbook of five transformers is analysed as five DTs and ranked
against each other.

**Check the columns were read correctly the first time you run it:**

```bash
python dt_analyze.py "DT data.xlsx" --inspect
```

That prints the detected mapping and exits without analysing anything.

---

## What you get

```
reports/
├── summary.csv              one row per DT, ranked worst first
├── 00_dt_comparison.png     bar chart ranking every DT
├── report.txt               the full console report, saved
└── <DT name>/
    ├── 01_24h_profile.png   hour-of-day R/Y/B currents vs unbalance
    ├── 02_daywise.png       per-day R/Y/B loading vs unbalance
    ├── 03_timeseries.png    full record, with imbalance slots shaded
    ├── 04_voltage.png       R/Y/B voltages and voltage unbalance
    ├── 05_neutral.png       neutral current against mean phase current
    ├── hourly_profile.csv   the 24-hour table behind chart 01
    ├── daywise.csv          the day-wise table behind chart 02
    ├── imbalance_slots.csv  every time slot that breached the limit
    └── recurring_slots.csv  which clock slot is habitually worst
```

`imbalance_slots.csv` is the file to feed into anything downstream. One row per
event:

| from | to | mins | severity | unbal% | I_R | I_Y | I_B | heavy | light | shift_amps |
|---|---|---|---|---|---|---|---|---|---|---|
| 08 Jun 20:45 | 09 Jun 01:30 | 285 | SEVERE | 71.4 | 36.2 | 25.4 | 9.7 | R | B | 12.4 |

Read as: for 4¾ hours from 20:45, R phase carried 36 A while B carried 10 A, and
moving about 12 A from R to B would have balanced it.

---

## Reading the output

The headline table ranks every DT:

```
rank  DT           verdict   avg unbal%  p95%  time>HIGH%  spread A   I_R   I_Y   I_B  heavy  light
   1  substation_1 SEVERE          53.0  87.1        92.3      36.8  61.7  60.7  30.1  R      B
   2  regulator    LOW LOAD        48.1  72.1        97.9       1.5   1.4   2.1   0.9  Y      B
```

Both show roughly 50 % unbalance, but only the first one matters. The second is
a lightly loaded unit whose three phases differ by 1.5 A — a true percentage,
but there is no load worth moving. That is what `LOW LOAD` means, and it is why
the ranking uses the verdict rather than the percentage alone.

### Verdicts

| Verdict | Meaning |
|---|---|
| `SEVERE` | average unbalance at or above `--severe`, or over the HIGH limit more than half the time |
| `HIGH` | at or above `--high`, or over that limit more than a fifth of the time |
| `WATCH` | at or above `--watch`, or over the HIGH limit at all |
| `OK` | balanced within limits |
| `LOW LOAD` | percentage is real but phases differ by less than `--min-spread` amps |
| `NO DATA` | never carried enough load to measure |

### Metrics

| Name | Definition |
|---|---|
| current unbalance % | `100 × max(abs(I_phase − I_avg)) / I_avg`, the maximum-deviation (NEMA / IEEE 141) form applied to current. 0 % is perfectly balanced. |
| spread A | `max(I_phase) − min(I_phase)`. The amps behind the percentage; a percentage alone hides whether the gap is 2 A or 60 A. |
| voltage unbalance % | the same formula on the three phase voltages. CEA and IEEE 141 treat 3 % as the ceiling for LT supply. |
| neutral % | `100 × I_neutral / I_avg`. A balanced three-phase load puts almost nothing on the neutral, so a high ratio independently confirms imbalance. |
| time>HIGH% | share of loaded readings at or above the HIGH limit. Distinguishes a brief spike from a permanent condition. |

---

## Options

```
--out DIR              output directory (default: dt_analysis_out)
--sheet NAME           read only this worksheet from Excel inputs
--map FILE.json        override column detection
--inspect              print detected columns and exit
--no-plots             skip chart generation
--dump-readings        also write every reading with its computed metrics

thresholds
--watch PCT            WATCH band, default 10
--high PCT             HIGH band and the slot trigger, default 20
--severe PCT           SEVERE band, default 35
--min-load A           ignore readings below this mean phase current, default 1.0
--min-spread A         below this mean spread, report LOW LOAD, default 5.0
--voltage-limit PCT    voltage unbalance limit, default 3
--neutral-limit PCT    neutral as % of phase current, default 20

slot detection
--slot WIDTH           slot width: 5min, 15min, 1h, default 15min
--min-duration MINS    discard windows shorter than this, default 15
--top-slots N          worst slots to print per DT, default 12

data quality
--max-current A        discard current readings above this, default 1000
--min-voltage V        discard voltage readings below this, default 50
--max-voltage V        discard voltage readings above this, default 500
--spike-factor N       discard readings above N × the column's 99th percentile,
                       0 disables the test, default 20
```

### Tuning the thresholds

The defaults follow common LT distribution practice, but they are not a
standard. Adjust them to your own operating policy:

```bash
# stricter: flag anything over 15 %, in 5-minute slots
python dt_analyze.py "DT data.xlsx" --high 15 --slot 5min --min-duration 5

# a large DT where only tens of amps of difference matter
python dt_analyze.py "DT data.xlsx" --min-spread 15
```

---

## Data quality

One corrupted meter reading destroys every average computed from it. In the
sample captures in this repository, a single row out of 71,478 reported
110,992,248 A on B phase, which dragged that phase's mean from 30 A to 1,583 A
and pointed the analysis at the wrong transformer entirely.

Two independent rules catch this before anything is averaged: an absolute
ceiling (`--max-current`), and a relative spike test against each column's own
99th percentile (`--spike-factor`), which adapts to each DT's normal operating
range. Rejected readings become blanks; they are never replaced with zero,
which would understate load, nor interpolated, which would invent data.

Every run reports what it discarded, per column:

```
data quality : 8 implausible reading(s) discarded (I_B=1, I_N=1, PF_B=2, V_B=4)
```

If that count is high, the readings themselves are worth investigating — it
usually points at RS-485 wiring or a failing CT rather than a load problem.

One trade-off worth knowing: a genuinely dead phase reads 0 V, and so does a
meter that has stopped responding. The default `--min-voltage 50` treats both
as dropouts. The current side still catches a dead phase, because 0 A on one
phase pushes current unbalance to 100 %. If you are specifically investigating
open-phase or blown-fuse events and want the 0 V readings kept, run with
`--min-voltage 0`.

---

## Input format

CSV, TSV, or Excel. The tool needs a timestamp column and the three phase
currents; everything else is optional and used when present.

Column names are detected automatically. Both the compact form the DTMS
firmware exports and verbose spellings work:

| Quantity | Recognised as |
|---|---|
| timestamp | `timestamp`, `time`, `datetime`, `date`, `ts` |
| phase current | `i1(A)`/`i2(A)`/`i3(A)`, `IR`/`IY`/`IB`, `Phase R Current (A)`, `R_Current` |
| phase voltage | `v1(V)`/`v2(V)`/`v3(V)`, `VR`/`VY`/`VB`, `Y Phase Voltage` |
| phase power | `p1(W)`, `PR`, `B_Power` |
| phase energy | `e1(kWh)`, `R_kWh` |
| power factor | `pf1`, `pf_r` |
| neutral current | `i_n(A)`, `i4`, `Neutral Current` |

Index `1`/`2`/`3` maps to `R`/`Y`/`B` and index `4` or `n` to neutral, matching
the PZEM meter addresses used by the firmware (`0x01` = R, `0x02` = Y,
`0x03` = B, `0x04` = Neutral).

### When detection fails

Run `--inspect` to see what was found, then supply a mapping file for whatever
is wrong. Only the keys you include are overridden:

```json
{
  "timestamp": "Reading Time",
  "current": { "R": "Red Amps", "Y": "Yellow Amps", "B": "Blue Amps" },
  "voltage": { "R": "Red Volts", "Y": "Yellow Volts", "B": "Blue Volts" },
  "neutral_current": "Neutral Amps"
}
```

```bash
python dt_analyze.py "DT data.xlsx" --map my_columns.json
```

---

## Notes and limitations

- **Percentages need load.** Below `--min-load` amps the percentage is dominated
  by sensor noise, so those readings are excluded from the percentage metrics
  and counted separately. They still appear on the current charts.
- **Time is approximated by reading count.** `time>HIGH%` is the share of
  readings, not of clock time. These agree while the logger samples at a steady
  rate; they diverge if sampling is irregular.
- **Logging gaps are respected.** Empty slots are dropped before windows are
  merged, so a gap in the data is never reported as a continuous imbalance.
- **Daily energy is only reported when it is trustworthy.** Per-phase kWh is
  differenced only if the register rises monotonically, because differencing a
  register that jumps around produces nonsense. Otherwise the column is omitted.
- **The three-phase currents must all be present** for a reading to get an
  unbalance figure. A two-phase average would quietly understate the deviation.
- **This measures unbalance, not its cause.** A chronically light phase usually
  means unevenly distributed single-phase consumers; a sudden change points at a
  blown fuse or an open phase. The charts narrow it down; the field visit
  confirms it.
