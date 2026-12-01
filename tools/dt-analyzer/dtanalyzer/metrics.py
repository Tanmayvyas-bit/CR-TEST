"""Imbalance maths: per-reading metrics, 24-hour profile, day-wise rollup.

Definitions used throughout
---------------------------
``I_avg``            mean of the three phase currents for a reading.
``current_unbal_pct``  ``100 * max(|I_phase - I_avg|) / I_avg``. This is the
                     maximum-deviation (NEMA / IEEE 141) form of unbalance,
                     applied to current. 0 % is perfectly balanced.
``voltage_unbal_pct``  the same formula applied to the three phase voltages.
``neutral_pct``      ``100 * I_N / I_avg``. On a balanced three-phase load the
                     neutral carries almost nothing, so a high ratio is an
                     independent confirmation of unbalance.
``spread_a``         ``max(I_phase) - min(I_phase)``, in amps. Useful because a
                     percentage alone hides whether the imbalance is 2 A or 60 A.

Readings taken while the DT is effectively unloaded are excluded from the
percentage metrics: at 0.3 A a 0.1 A difference reads as 30 % unbalance and
would swamp the real picture. ``Thresholds.min_load_a`` sets that floor.
"""

from __future__ import annotations

from dataclasses import dataclass

import numpy as np
import pandas as pd

from .clean import CleaningReport, clean
from .loader import PHASES, Dataset

CURRENT_COLUMNS = [f"I_{p}" for p in PHASES]
VOLTAGE_COLUMNS = [f"V_{p}" for p in PHASES]
ENERGY_COLUMNS = [f"E_{p}" for p in PHASES]

SEVERITY_ORDER = ["OK", "WATCH", "HIGH", "SEVERE"]


@dataclass
class Thresholds:
    """Tunable limits. Defaults follow common LT distribution practice."""

    # Current unbalance bands, in percent.
    watch: float = 10.0
    high: float = 20.0
    severe: float = 35.0
    # Ignore readings where the mean phase current is below this, in amps.
    min_load_a: float = 1.0
    # Below this mean phase-to-phase spread the unbalance percentage is real but
    # not worth acting on: a 50 % unbalance across 1.4/2.1/0.9 A is 1.2 A of
    # difference, and no load is going to be moved for that.
    min_spread_a: float = 5.0
    # Voltage unbalance limit, in percent. CEA / IEEE 141 treat 3 % as the
    # ceiling for LT supply, with 2 % as the comfortable target.
    voltage_limit: float = 3.0
    # Neutral current as a percentage of mean phase current.
    neutral_limit: float = 20.0

    # Data-quality guards, applied before any averaging. See clean.py.
    max_current_a: float = 1000.0
    min_voltage_v: float = 50.0
    max_voltage_v: float = 500.0
    spike_factor: float = 20.0

    def classify(self, unbalance_pct: float) -> str:
        if not np.isfinite(unbalance_pct):
            return "OK"
        if unbalance_pct >= self.severe:
            return "SEVERE"
        if unbalance_pct >= self.high:
            return "HIGH"
        if unbalance_pct >= self.watch:
            return "WATCH"
        return "OK"


def _max_deviation_pct(frame: pd.DataFrame, columns: list[str]) -> tuple[pd.Series, pd.Series]:
    """Return ``(average, max-deviation percent)`` across the given columns.

    The percentage is only defined where all three phases were measured. A
    two-phase average would quietly understate the deviation, so those readings
    yield NaN instead.
    """
    values = frame[columns]
    average = values.mean(axis=1)
    deviation = values.sub(average, axis=0).abs().max(axis=1)
    with np.errstate(divide="ignore", invalid="ignore"):
        percent = 100.0 * deviation / average.replace(0.0, np.nan)
    percent = percent.where(values.notna().all(axis=1))
    return average, percent


def compute(dataset: Dataset, thresholds: Thresholds) -> tuple[pd.DataFrame, CleaningReport]:
    """Clean the readings, then add the per-reading imbalance metrics."""
    frame, cleaning = clean(
        dataset.frame,
        max_current_a=thresholds.max_current_a,
        min_voltage_v=thresholds.min_voltage_v,
        max_voltage_v=thresholds.max_voltage_v,
        spike_factor=thresholds.spike_factor,
    )

    frame["I_avg"], frame["current_unbal_pct"] = _max_deviation_pct(frame, CURRENT_COLUMNS)
    complete = frame[CURRENT_COLUMNS].notna().all(axis=1)
    frame["I_spread_a"] = (
        frame[CURRENT_COLUMNS].max(axis=1) - frame[CURRENT_COLUMNS].min(axis=1)
    ).where(complete)
    frame["heaviest_phase"] = (
        frame[CURRENT_COLUMNS].idxmax(axis=1).str.removeprefix("I_")
    )
    frame["lightest_phase"] = (
        frame[CURRENT_COLUMNS].idxmin(axis=1).str.removeprefix("I_")
    )

    # Blank the percentage where the DT is essentially unloaded.
    unloaded = frame["I_avg"] < thresholds.min_load_a
    frame.loc[unloaded, "current_unbal_pct"] = np.nan
    frame["loaded"] = ~unloaded

    if all(column in frame for column in VOLTAGE_COLUMNS):
        frame["V_avg"], frame["voltage_unbal_pct"] = _max_deviation_pct(
            frame, VOLTAGE_COLUMNS
        )

    if "I_N" in frame:
        with np.errstate(divide="ignore", invalid="ignore"):
            frame["neutral_pct"] = 100.0 * frame["I_N"] / frame["I_avg"].replace(0.0, np.nan)
        frame.loc[unloaded, "neutral_pct"] = np.nan

    frame["severity"] = [thresholds.classify(v) for v in frame["current_unbal_pct"]]
    frame.loc[~frame["loaded"], "severity"] = "OK"
    return frame, cleaning


def _safe(value) -> float:
    try:
        number = float(value)
    except (TypeError, ValueError):
        return float("nan")
    return number if np.isfinite(number) else float("nan")


def energy_is_cumulative(frame: pd.DataFrame) -> bool:
    """True when the energy columns look like real rising meter registers.

    The DTMS exports kWh straight from the PZEM registers, which normally only
    climb. Some captures contain per-phase energy that jumps around instead, and
    differencing those would produce nonsense daily figures, so check first.
    """
    present = [c for c in ENERGY_COLUMNS if c in frame]
    if not present:
        return False
    for column in present:
        diffs = frame[column].dropna().diff().dropna()
        if diffs.empty or diffs.sum() <= 0:
            return False
        if (diffs >= -1e-9).mean() < 0.95:
            return False
    return True


def hourly_profile(frame: pd.DataFrame, thresholds: Thresholds) -> pd.DataFrame:
    """Average behaviour by hour of day, pooled over every day in the file.

    This is the "24 hour" view: it answers which hours of a typical day the DT
    runs out of balance.
    """
    grouped = frame.groupby(frame.index.hour)
    profile = pd.DataFrame(index=pd.Index(range(24), name="hour"))

    for phase in PHASES:
        profile[f"I_{phase}_mean_a"] = grouped[f"I_{phase}"].mean()
    profile["I_avg_a"] = grouped["I_avg"].mean()
    profile["unbal_mean_pct"] = grouped["current_unbal_pct"].mean()
    profile["unbal_p95_pct"] = grouped["current_unbal_pct"].quantile(0.95)
    profile["unbal_max_pct"] = grouped["current_unbal_pct"].max()
    profile["spread_mean_a"] = grouped["I_spread_a"].mean()
    if "neutral_pct" in frame:
        profile["neutral_mean_pct"] = grouped["neutral_pct"].mean()
    if "voltage_unbal_pct" in frame:
        profile["v_unbal_mean_pct"] = grouped["voltage_unbal_pct"].mean()
    profile["readings"] = grouped.size()

    profile["over_threshold"] = profile["unbal_mean_pct"] >= thresholds.high
    profile["verdict"] = [thresholds.classify(v) for v in profile["unbal_mean_pct"]]
    return profile.reset_index()


def daily_summary(frame: pd.DataFrame, thresholds: Thresholds) -> pd.DataFrame:
    """One row per calendar day: the day-wise view."""
    dates = frame.index.normalize()
    grouped = frame.groupby(dates)

    daily = pd.DataFrame(index=grouped.size().index)
    daily.index.name = "date"

    for phase in PHASES:
        daily[f"I_{phase}_mean_a"] = grouped[f"I_{phase}"].mean()
        daily[f"I_{phase}_max_a"] = grouped[f"I_{phase}"].max()
    daily["I_avg_a"] = grouped["I_avg"].mean()
    daily["unbal_mean_pct"] = grouped["current_unbal_pct"].mean()
    daily["unbal_p95_pct"] = grouped["current_unbal_pct"].quantile(0.95)
    daily["unbal_max_pct"] = grouped["current_unbal_pct"].max()
    daily["spread_mean_a"] = grouped["I_spread_a"].mean()
    daily["spread_max_a"] = grouped["I_spread_a"].max()

    if "neutral_pct" in frame:
        daily["neutral_mean_pct"] = grouped["neutral_pct"].mean()
        daily["neutral_max_pct"] = grouped["neutral_pct"].max()
    if "voltage_unbal_pct" in frame:
        daily["v_unbal_mean_pct"] = grouped["voltage_unbal_pct"].mean()
        daily["v_unbal_max_pct"] = grouped["voltage_unbal_pct"].max()

    # Share of loaded readings that breached the HIGH band. Reading counts stand
    # in for time, which is sound because the logger samples at a steady rate.
    loaded = frame["loaded"]
    over = frame["current_unbal_pct"] >= thresholds.high
    daily["pct_time_over_high"] = (
        over.groupby(dates).sum() / loaded.groupby(dates).sum().replace(0, np.nan) * 100.0
    )

    daily["heaviest_phase"] = grouped["heaviest_phase"].agg(
        lambda s: s.mode().iat[0] if not s.mode().empty else ""
    )
    daily["lightest_phase"] = grouped["lightest_phase"].agg(
        lambda s: s.mode().iat[0] if not s.mode().empty else ""
    )

    if energy_is_cumulative(frame):
        for phase in PHASES:
            column = f"E_{phase}"
            rises = frame[column].diff().clip(lower=0)
            daily[f"E_{phase}_kwh"] = rises.groupby(dates).sum()

    daily["readings"] = grouped.size()
    # Same rule as the overall verdict, so a day cannot read WATCH while the DT
    # it belongs to reads HIGH on identical numbers.
    daily["verdict"] = [
        verdict_for(mean, over, spread, thresholds)
        for mean, over, spread in zip(
            daily["unbal_mean_pct"], daily["pct_time_over_high"], daily["spread_mean_a"]
        )
    ]
    return daily.reset_index()


# Worst first. Used to rank DTs so that a real problem always sorts above a
# lightly loaded unit whose percentage merely looks alarming.
VERDICT_RANK = ["SEVERE", "HIGH", "WATCH", "OK", "LOW LOAD", "NO DATA"]


def verdict_for(
    avg_unbal: float,
    pct_time_over_high: float,
    mean_spread_a: float,
    thresholds: Thresholds,
) -> str:
    """Overall verdict for a DT, from severity, persistence and absolute load.

    ``LOW LOAD`` means the percentage is high but the phases differ by less than
    ``min_spread_a`` amps, so there is no load worth moving. It is reported
    separately rather than as OK, because the percentage is still a true
    reading and may matter once the DT is loaded.
    """
    if not np.isfinite(avg_unbal):
        return "NO DATA"

    if avg_unbal >= thresholds.severe or pct_time_over_high >= 50:
        verdict = "SEVERE"
    elif avg_unbal >= thresholds.high or pct_time_over_high >= 20:
        verdict = "HIGH"
    elif avg_unbal >= thresholds.watch or pct_time_over_high > 0:
        verdict = "WATCH"
    else:
        verdict = "OK"

    # Only ever downgrade an alarm. A balanced DT has a small spread by
    # definition, so applying this to an OK verdict would relabel healthy
    # transformers as LOW LOAD.
    if (
        verdict != "OK"
        and np.isfinite(mean_spread_a)
        and mean_spread_a < thresholds.min_spread_a
    ):
        return "LOW LOAD"
    return verdict


def rank(summary: pd.DataFrame) -> pd.DataFrame:
    """Order DTs worst first: by verdict band, then by average unbalance."""
    ordered = summary.copy()
    ordered["_band"] = ordered["verdict"].apply(
        lambda v: VERDICT_RANK.index(v) if v in VERDICT_RANK else len(VERDICT_RANK)
    )
    ordered = ordered.sort_values(
        ["_band", "avg_unbal_pct"], ascending=[True, False], na_position="last"
    )
    return ordered.drop(columns="_band").reset_index(drop=True)


def summarise(
    dataset: Dataset,
    frame: pd.DataFrame,
    thresholds: Thresholds,
    cleaning: CleaningReport | None = None,
) -> dict:
    """Headline figures for one DT, used for the ranked comparison table."""
    loaded = frame[frame["loaded"]]
    unbalance = loaded["current_unbal_pct"].dropna()

    avg_unbal = _safe(unbalance.mean())
    over_high = (
        float((unbalance >= thresholds.high).mean() * 100.0) if not unbalance.empty
        else float("nan")
    )

    phase_means = {p: _safe(frame[f"I_{p}"].mean()) for p in PHASES}
    finite_means = {p: v for p, v in phase_means.items() if np.isfinite(v)}
    heaviest = lightest = ""
    if finite_means:
        heaviest = max(finite_means, key=finite_means.get)
        lightest = min(finite_means, key=finite_means.get)
        # On a dead or exactly balanced DT every phase is equal, and naming the
        # same phase as both heaviest and lightest just looks like a bug.
        if finite_means[heaviest] - finite_means[lightest] < 0.01:
            heaviest = lightest = ""

    span_hours = float("nan")
    if len(frame.index) > 1:
        span_hours = (frame.index[-1] - frame.index[0]).total_seconds() / 3600.0

    row = {
        "dt": dataset.name,
        "source": dataset.source,
        "readings": int(len(frame)),
        "first_reading": frame.index[0] if len(frame) else pd.NaT,
        "last_reading": frame.index[-1] if len(frame) else pd.NaT,
        "span_hours": round(span_hours, 2) if np.isfinite(span_hours) else "",
        "days": int(frame.index.normalize().nunique()) if len(frame) else 0,
        "avg_unbal_pct": avg_unbal,
        "p95_unbal_pct": _safe(unbalance.quantile(0.95)) if not unbalance.empty else float("nan"),
        "max_unbal_pct": _safe(unbalance.max()) if not unbalance.empty else float("nan"),
        "pct_time_over_high": over_high,
        "mean_spread_a": _safe(loaded["I_spread_a"].mean()),
        "max_spread_a": _safe(frame["I_spread_a"].max()),
        "heaviest_phase": heaviest,
        "lightest_phase": lightest,
    }
    for phase in PHASES:
        row[f"I_{phase}_mean_a"] = phase_means[phase]

    if "neutral_pct" in frame:
        row["neutral_mean_pct"] = _safe(loaded["neutral_pct"].mean())
        row["neutral_max_pct"] = _safe(loaded["neutral_pct"].max())
    if "voltage_unbal_pct" in frame:
        row["v_unbal_mean_pct"] = _safe(frame["voltage_unbal_pct"].mean())
        row["v_unbal_max_pct"] = _safe(frame["voltage_unbal_pct"].max())
        row["v_over_limit_pct_time"] = _safe(
            (frame["voltage_unbal_pct"] >= thresholds.voltage_limit).mean() * 100.0
        )

    row["verdict"] = verdict_for(avg_unbal, over_high, row["mean_spread_a"], thresholds)
    row["discarded_readings"] = cleaning.total_rejected if cleaning else 0
    return row
