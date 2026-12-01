"""Find the time slots in which a DT actually runs out of balance.

Raw readings arrive every few seconds and a single noisy sample should not
count as an imbalance event. So the readings are first bucketed into fixed
slots (15 minutes by default), then neighbouring slots that breach the
threshold are merged into one window, and finally windows shorter than
``min_minutes`` are dropped.

Each surviving window names the heaviest and lightest phase and how many amps
would have to move between them to balance the load, which is the input a
phase-swap decision actually needs.
"""

from __future__ import annotations

import numpy as np
import pandas as pd

from .loader import PHASES
from .metrics import Thresholds


def slot_table(frame: pd.DataFrame, slot: str = "15min") -> pd.DataFrame:
    """Bucket the readings into fixed-width slots.

    Slots containing no readings are dropped, so a logging gap cannot be
    mistaken for a continuous imbalance window.
    """
    resampled = frame.resample(slot)

    table = pd.DataFrame(index=resampled.size().index)
    table.index.name = "slot_start"
    table["readings"] = resampled.size()

    for phase in PHASES:
        table[f"I_{phase}_a"] = resampled[f"I_{phase}"].mean()
    table["I_avg_a"] = resampled["I_avg"].mean()
    table["unbal_mean_pct"] = resampled["current_unbal_pct"].mean()
    table["unbal_max_pct"] = resampled["current_unbal_pct"].max()
    table["spread_a"] = resampled["I_spread_a"].mean()
    if "neutral_pct" in frame:
        table["neutral_pct"] = resampled["neutral_pct"].mean()
    if "I_N" in frame:
        table["I_N_a"] = resampled["I_N"].mean()
    if "voltage_unbal_pct" in frame:
        table["v_unbal_pct"] = resampled["voltage_unbal_pct"].mean()

    return table[table["readings"] > 0]


def _phase_extremes(row: pd.Series) -> tuple[str, str]:
    currents = {p: row.get(f"I_{p}_a", np.nan) for p in PHASES}
    usable = {p: v for p, v in currents.items() if np.isfinite(v)}
    if not usable:
        return "", ""
    return max(usable, key=usable.get), min(usable, key=usable.get)


def imbalance_windows(
    table: pd.DataFrame,
    thresholds: Thresholds,
    slot: str = "15min",
    min_minutes: float = 15.0,
) -> pd.DataFrame:
    """Merge threshold-breaching slots into windows, one row per window."""
    slot_delta = pd.Timedelta(slot)
    slot_minutes = slot_delta.total_seconds() / 60.0

    breaching = table[table["unbal_mean_pct"] >= thresholds.high]
    if breaching.empty:
        return pd.DataFrame(
            columns=[
                "start", "end", "duration_min", "slots", "unbal_mean_pct",
                "unbal_peak_pct", "I_R_a", "I_Y_a", "I_B_a", "I_avg_a",
                "spread_a", "heaviest_phase", "lightest_phase",
                "shift_amps", "severity", "action",
            ]
        )

    # A new window starts whenever the previous breaching slot is not adjacent.
    starts = breaching.index.to_series()
    new_window = starts.diff() != slot_delta
    group_ids = new_window.cumsum()

    rows = []
    for _, block in breaching.groupby(group_ids.to_numpy()):
        duration = len(block) * slot_minutes
        if duration < min_minutes:
            continue

        # Average each phase over the window, weighted by readings per slot so
        # a sparse slot does not count as much as a full one.
        weights = block["readings"]
        weighted = {}
        for column in [f"I_{p}_a" for p in PHASES] + ["I_avg_a", "spread_a"]:
            values = block[column]
            mask = values.notna()
            weighted[column] = (
                float(np.average(values[mask], weights=weights[mask]))
                if mask.any() and weights[mask].sum() > 0 else float("nan")
            )

        summary = pd.Series(weighted)
        heaviest, lightest = _phase_extremes(summary)

        # Amps that need to move off the heaviest phase to reach the mean.
        shift = float("nan")
        if heaviest and np.isfinite(summary["I_avg_a"]):
            shift = summary[f"I_{heaviest}_a"] - summary["I_avg_a"]

        mean_unbal = float(np.average(block["unbal_mean_pct"], weights=weights))
        severity = thresholds.classify(mean_unbal)
        action = (
            f"shift ~{shift:.1f} A from {heaviest} to {lightest}"
            if heaviest and lightest and np.isfinite(shift) else ""
        )

        row = {
            "start": block.index[0],
            "end": block.index[-1] + slot_delta,
            "duration_min": round(duration, 1),
            "slots": len(block),
            "unbal_mean_pct": round(mean_unbal, 2),
            "unbal_peak_pct": round(float(block["unbal_max_pct"].max()), 2),
            "I_avg_a": round(summary["I_avg_a"], 2),
            "spread_a": round(summary["spread_a"], 2),
            "heaviest_phase": heaviest,
            "lightest_phase": lightest,
            "shift_amps": round(shift, 2) if np.isfinite(shift) else "",
            "severity": severity,
            "action": action,
        }
        for phase in PHASES:
            row[f"I_{phase}_a"] = round(summary[f"I_{phase}_a"], 2)
        if "neutral_pct" in block:
            row["neutral_peak_pct"] = round(float(block["neutral_pct"].max()), 2)
        rows.append(row)

    if not rows:
        return pd.DataFrame(columns=["start", "end", "duration_min"])

    windows = pd.DataFrame(rows)
    ordered = [
        "start", "end", "duration_min", "slots", "severity",
        "unbal_mean_pct", "unbal_peak_pct",
        "I_R_a", "I_Y_a", "I_B_a", "I_avg_a", "spread_a",
        "heaviest_phase", "lightest_phase", "shift_amps", "action",
    ]
    ordered += [c for c in windows.columns if c not in ordered]
    return windows[ordered].sort_values("start").reset_index(drop=True)


def recurring_slots(table: pd.DataFrame, thresholds: Thresholds) -> pd.DataFrame:
    """Which clock slot of the day is habitually out of balance.

    Groups every slot by its time of day across all days, so a daily evening
    peak shows up even when no single day looks alarming on its own.
    """
    if table.empty:
        return pd.DataFrame(columns=["time_of_day", "unbal_mean_pct", "days_seen"])

    time_of_day = table.index.time
    grouped = table.groupby(time_of_day)

    recurring = pd.DataFrame(index=pd.Index(sorted(set(time_of_day)), name="time_of_day"))
    recurring["unbal_mean_pct"] = grouped["unbal_mean_pct"].mean().round(2)
    recurring["unbal_max_pct"] = grouped["unbal_max_pct"].max().round(2)
    for phase in PHASES:
        recurring[f"I_{phase}_a"] = grouped[f"I_{phase}_a"].mean().round(2)
    recurring["days_seen"] = grouped.size()
    recurring["days_over_high"] = grouped["unbal_mean_pct"].agg(
        lambda s: int((s >= thresholds.high).sum())
    )
    recurring["verdict"] = [thresholds.classify(v) for v in recurring["unbal_mean_pct"]]
    return recurring.reset_index()
