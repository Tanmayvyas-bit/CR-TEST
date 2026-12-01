"""Reject physically impossible readings before any averaging happens.

PZEM meters on a noisy RS-485 run occasionally return a corrupted register, and
a single bad sample wrecks every mean computed from it. In the sample captures
shipped with this repo, one row out of 71,478 reported 110,992,248 A on B
phase, which on its own dragged that phase's average from 30 A to 1,583 A and
would have pointed the analysis at the wrong transformer entirely.

Two independent rules catch this, and both are reported rather than applied
silently:

* an absolute ceiling, because no LT distribution feeder carries 1,000 A; and
* a relative spike test against the column's own 99th percentile, which adapts
  to each DT's normal operating range instead of assuming one.

Rejected readings become NaN. They are never silently replaced with zero, which
would understate the load, nor interpolated, which would invent data.
"""

from __future__ import annotations

from dataclasses import dataclass, field

import numpy as np
import pandas as pd

from .loader import PHASES

CURRENT_COLUMNS = [f"I_{p}" for p in PHASES] + ["I_N"]
VOLTAGE_COLUMNS = [f"V_{p}" for p in PHASES]
PF_COLUMNS = [f"PF_{p}" for p in PHASES]


@dataclass
class CleaningReport:
    """How many readings each rule discarded, per column."""

    total_rows: int = 0
    dropped_rows: int = 0
    rejected: dict[str, int] = field(default_factory=dict)

    @property
    def total_rejected(self) -> int:
        return sum(self.rejected.values())

    def describe(self) -> str:
        if not self.total_rejected and not self.dropped_rows:
            return "no implausible readings found"
        parts = [
            f"{column}={count}"
            for column, count in sorted(self.rejected.items())
            if count
        ]
        summary = f"{self.total_rejected} implausible reading(s) discarded"
        if parts:
            summary += " (" + ", ".join(parts) + ")"
        if self.dropped_rows:
            summary += f"; {self.dropped_rows} row(s) left with no usable current"
        return summary


def clean(
    frame: pd.DataFrame,
    max_current_a: float,
    min_voltage_v: float,
    max_voltage_v: float,
    spike_factor: float,
) -> tuple[pd.DataFrame, CleaningReport]:
    """Null out implausible readings and report what was removed."""
    cleaned = frame.copy()
    report = CleaningReport(total_rows=len(frame))

    for column in CURRENT_COLUMNS:
        if column not in cleaned:
            continue
        values = cleaned[column]
        bad = (values < 0) | (values > max_current_a)

        # Base the spike test on the readings that survived the hard ceiling, so
        # the outlier cannot inflate the percentile meant to detect it.
        surviving = values[~bad & values.notna()]
        if len(surviving) > 20 and spike_factor > 0:
            reference = float(surviving.quantile(0.99))
            if np.isfinite(reference) and reference > 0:
                bad |= values > reference * spike_factor

        count = int((bad & values.notna()).sum())
        if count:
            cleaned.loc[bad, column] = np.nan
            report.rejected[column] = count

    for column in VOLTAGE_COLUMNS:
        if column not in cleaned:
            continue
        values = cleaned[column]
        bad = (values < min_voltage_v) | (values > max_voltage_v)
        count = int((bad & values.notna()).sum())
        if count:
            cleaned.loc[bad, column] = np.nan
            report.rejected[column] = count

    for column in PF_COLUMNS:
        if column not in cleaned:
            continue
        values = cleaned[column]
        bad = values.abs() > 1.0
        count = int((bad & values.notna()).sum())
        if count:
            cleaned.loc[bad, column] = np.nan
            report.rejected[column] = count

    # A row with no usable phase current tells us nothing about balance.
    phase_currents = [f"I_{p}" for p in PHASES]
    usable = cleaned[phase_currents].notna().any(axis=1)
    report.dropped_rows = int((~usable).sum())
    return cleaned[usable], report
