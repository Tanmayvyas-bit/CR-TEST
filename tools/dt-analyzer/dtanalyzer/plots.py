"""Charts for comparing R, Y and B behaviour and spotting imbalance visually.

Every chart is written as a PNG so it can be dropped straight into a report.
Phase colours stay consistent across all of them: R red, Y amber, B blue.
"""

from __future__ import annotations

from pathlib import Path

import matplotlib

matplotlib.use("Agg")  # no display needed; must be set before pyplot is imported

import matplotlib.dates as mdates
import matplotlib.pyplot as plt
import numpy as np
import pandas as pd

from .loader import PHASES
from .metrics import Thresholds

PHASE_COLOURS = {"R": "#d62728", "Y": "#d4a017", "B": "#1f77b4"}
UNBALANCE_COLOUR = "#6a3d9a"
VERDICT_COLOURS = {
    "OK": "#2ca02c",
    "WATCH": "#d4a017",
    "HIGH": "#ff7f0e",
    "SEVERE": "#d62728",
    "LOW LOAD": "#7f7f7f",
    "NO DATA": "#bbbbbb",
}

plt.rcParams.update(
    {
        "figure.dpi": 110,
        "savefig.dpi": 130,
        "figure.autolayout": False,
        "axes.grid": True,
        "grid.alpha": 0.25,
        "axes.spines.top": False,
        "axes.spines.right": False,
        "font.size": 9,
    }
)


def _save(figure: plt.Figure, path: Path) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    figure.savefig(path, bbox_inches="tight")
    plt.close(figure)
    return path


def _add_headroom(axis: plt.Axes, factor: float) -> None:
    """Grow the top of an axis so a legend can sit clear of the data."""
    bottom, top = axis.get_ylim()
    if np.isfinite(top) and top > bottom:
        axis.set_ylim(bottom, bottom + (top - bottom) * factor)


def _thin(frame: pd.DataFrame, max_points: int = 2500) -> pd.DataFrame:
    """Average the frame down to a drawable number of points."""
    if len(frame) <= max_points or len(frame.index) < 2:
        return frame
    span_seconds = (frame.index[-1] - frame.index[0]).total_seconds()
    step = max(int(span_seconds / max_points), 1)
    numeric = frame.select_dtypes(include="number")
    return numeric.resample(f"{step}s").mean().dropna(how="all")


def _time_axis(axis: plt.Axes, frame: pd.DataFrame) -> None:
    span_hours = (
        (frame.index[-1] - frame.index[0]).total_seconds() / 3600.0
        if len(frame.index) > 1 else 0.0
    )
    # Below a week the locator places sub-daily ticks, so the time has to be
    # shown or several ticks end up with the same label.
    if span_hours <= 24 * 7:
        axis.xaxis.set_major_formatter(mdates.DateFormatter("%d %b\n%H:%M"))
    else:
        axis.xaxis.set_major_formatter(mdates.DateFormatter("%d %b"))


def plot_24h_profile(
    profile: pd.DataFrame, thresholds: Thresholds, name: str, path: Path
) -> Path:
    """Hour-of-day profile: phase currents against unbalance, pooled over days."""
    figure, current_axis = plt.subplots(figsize=(11, 5))

    hours = profile["hour"]
    for phase in PHASES:
        current_axis.plot(
            hours, profile[f"I_{phase}_mean_a"],
            marker="o", markersize=3.5, linewidth=1.8,
            color=PHASE_COLOURS[phase], label=f"{phase} phase",
        )
    current_axis.set_xlabel("Hour of day")
    current_axis.set_ylabel("Mean phase current (A)")
    current_axis.set_xticks(range(0, 24))
    current_axis.set_xlim(-0.5, 23.5)

    unbalance_axis = current_axis.twinx()
    unbalance_axis.grid(False)
    unbalance_axis.plot(
        hours, profile["unbal_mean_pct"],
        color=UNBALANCE_COLOUR, linewidth=2.2, linestyle="--",
        label="Current unbalance (mean)",
    )
    if "unbal_p95_pct" in profile:
        unbalance_axis.fill_between(
            hours, profile["unbal_mean_pct"], profile["unbal_p95_pct"],
            color=UNBALANCE_COLOUR, alpha=0.12, label="mean to 95th percentile",
        )
    unbalance_axis.axhline(
        thresholds.high, color="#ff7f0e", linewidth=1.2, linestyle=":",
        label=f"HIGH limit ({thresholds.high:g}%)",
    )
    unbalance_axis.set_ylabel("Current unbalance (%)", color=UNBALANCE_COLOUR)
    unbalance_axis.tick_params(axis="y", labelcolor=UNBALANCE_COLOUR)
    unbalance_axis.set_ylim(bottom=0)

    # Shade the hours whose average breaches the HIGH band.
    for hour in profile.loc[profile["over_threshold"], "hour"]:
        current_axis.axvspan(hour - 0.5, hour + 0.5, color="#ff7f0e", alpha=0.10, zorder=0)

    _add_headroom(current_axis, 1.30)
    _add_headroom(unbalance_axis, 1.30)

    handles = current_axis.get_legend_handles_labels()
    extra = unbalance_axis.get_legend_handles_labels()
    current_axis.legend(
        handles[0] + extra[0], handles[1] + extra[1],
        loc="upper left", fontsize=8, ncol=2, framealpha=0.95,
    )
    current_axis.set_title(
        f"{name} — 24 hour profile (shaded hours exceed the HIGH unbalance limit)"
    )
    return _save(figure, path)


def plot_daywise(
    daily: pd.DataFrame, thresholds: Thresholds, name: str, path: Path
) -> Path:
    """Day-by-day phase loading with the daily unbalance overlaid."""
    figure, current_axis = plt.subplots(figsize=(max(7.0, 1.6 * len(daily) + 4), 5))

    positions = np.arange(len(daily))
    width = 0.26
    for offset, phase in zip((-width, 0.0, width), PHASES):
        current_axis.bar(
            positions + offset, daily[f"I_{phase}_mean_a"], width,
            color=PHASE_COLOURS[phase], label=f"{phase} phase", edgecolor="white",
            linewidth=0.4,
        )
    current_axis.set_ylabel("Mean phase current (A)")
    current_axis.set_xticks(positions)
    current_axis.set_xticklabels(
        [pd.Timestamp(d).strftime("%d %b") for d in daily["date"]], rotation=0
    )
    current_axis.set_xlabel("Date")

    unbalance_axis = current_axis.twinx()
    unbalance_axis.grid(False)
    unbalance_axis.plot(
        positions, daily["unbal_mean_pct"],
        color=UNBALANCE_COLOUR, marker="o", linewidth=2.2, label="Unbalance (daily mean)",
    )
    unbalance_axis.plot(
        positions, daily["unbal_max_pct"],
        color=UNBALANCE_COLOUR, marker="^", markersize=4, linewidth=1.0,
        linestyle="--", alpha=0.7, label="Unbalance (daily max)",
    )
    unbalance_axis.axhline(
        thresholds.high, color="#ff7f0e", linewidth=1.2, linestyle=":",
        label=f"HIGH limit ({thresholds.high:g}%)",
    )
    unbalance_axis.set_ylabel("Current unbalance (%)", color=UNBALANCE_COLOUR)
    unbalance_axis.tick_params(axis="y", labelcolor=UNBALANCE_COLOUR)
    unbalance_axis.set_ylim(bottom=0)

    # Headroom so the legend cannot sit on top of the bars or the trend lines.
    _add_headroom(current_axis, 1.42)
    _add_headroom(unbalance_axis, 1.42)
    current_axis.margins(x=0.08)

    handles = current_axis.get_legend_handles_labels()
    extra = unbalance_axis.get_legend_handles_labels()
    current_axis.legend(
        handles[0] + extra[0], handles[1] + extra[1],
        loc="upper left", fontsize=8, ncol=2, framealpha=0.95,
    )
    current_axis.set_title(f"{name} — day-wise phase loading and unbalance")
    return _save(figure, path)


def plot_timeseries(
    frame: pd.DataFrame,
    windows: pd.DataFrame,
    thresholds: Thresholds,
    name: str,
    path: Path,
) -> Path:
    """Full-record R/Y/B currents above the unbalance trace, with slots marked."""
    plot_frame = _thin(frame)
    figure, (current_axis, unbalance_axis) = plt.subplots(
        2, 1, figsize=(12, 7), sharex=True,
        gridspec_kw={"height_ratios": [2.0, 1.2], "hspace": 0.12},
    )

    for phase in PHASES:
        current_axis.plot(
            plot_frame.index, plot_frame[f"I_{phase}"],
            color=PHASE_COLOURS[phase], linewidth=1.0, label=f"{phase} phase",
        )
    current_axis.set_ylabel("Phase current (A)")
    current_axis.legend(loc="upper left", fontsize=8, ncol=3, framealpha=0.9)
    current_axis.set_title(f"{name} — phase currents and unbalance over the full record")

    unbalance_axis.plot(
        plot_frame.index, plot_frame["current_unbal_pct"],
        color=UNBALANCE_COLOUR, linewidth=1.0,
    )
    for limit, colour, label in (
        (thresholds.watch, "#d4a017", f"WATCH {thresholds.watch:g}%"),
        (thresholds.high, "#ff7f0e", f"HIGH {thresholds.high:g}%"),
        (thresholds.severe, "#d62728", f"SEVERE {thresholds.severe:g}%"),
    ):
        unbalance_axis.axhline(limit, color=colour, linewidth=1.0, linestyle=":", label=label)
    unbalance_axis.set_ylabel("Current unbalance (%)")
    unbalance_axis.set_ylim(bottom=0)
    unbalance_axis.legend(loc="upper left", fontsize=8, ncol=3, framealpha=0.9)

    # Mark every detected imbalance window on both panels.
    if not windows.empty and "start" in windows:
        for _, window in windows.iterrows():
            for axis in (current_axis, unbalance_axis):
                axis.axvspan(window["start"], window["end"],
                             color="#ff7f0e", alpha=0.13, zorder=0)

    _time_axis(unbalance_axis, plot_frame)
    figure.autofmt_xdate(rotation=0, ha="center")
    return _save(figure, path)


def plot_voltage(frame: pd.DataFrame, thresholds: Thresholds, name: str, path: Path) -> Path:
    """R/Y/B voltages with the voltage unbalance trace underneath."""
    plot_frame = _thin(frame)
    figure, (voltage_axis, unbalance_axis) = plt.subplots(
        2, 1, figsize=(12, 6.5), sharex=True,
        gridspec_kw={"height_ratios": [2.0, 1.0], "hspace": 0.12},
    )

    for phase in PHASES:
        column = f"V_{phase}"
        if column in plot_frame:
            voltage_axis.plot(
                plot_frame.index, plot_frame[column],
                color=PHASE_COLOURS[phase], linewidth=1.0, label=f"{phase} phase",
            )
    voltage_axis.set_ylabel("Phase voltage (V)")
    voltage_axis.legend(loc="upper left", fontsize=8, ncol=3, framealpha=0.9)
    voltage_axis.set_title(f"{name} — phase voltages and voltage unbalance")

    unbalance_axis.plot(
        plot_frame.index, plot_frame["voltage_unbal_pct"],
        color=UNBALANCE_COLOUR, linewidth=1.0,
    )
    unbalance_axis.axhline(
        thresholds.voltage_limit, color="#d62728", linewidth=1.1, linestyle=":",
        label=f"limit {thresholds.voltage_limit:g}%",
    )
    unbalance_axis.set_ylabel("Voltage unbalance (%)")
    unbalance_axis.set_ylim(bottom=0)
    unbalance_axis.legend(loc="upper left", fontsize=8, framealpha=0.9)

    _time_axis(unbalance_axis, plot_frame)
    figure.autofmt_xdate(rotation=0, ha="center")
    return _save(figure, path)


def plot_neutral(frame: pd.DataFrame, thresholds: Thresholds, name: str, path: Path) -> Path:
    """Neutral current against mean phase current: the independent imbalance check."""
    plot_frame = _thin(frame)
    figure, axis = plt.subplots(figsize=(12, 4.6))

    axis.plot(plot_frame.index, plot_frame["I_avg_a" if "I_avg_a" in plot_frame else "I_avg"],
              color="#555555", linewidth=1.0, label="Mean phase current")
    axis.plot(plot_frame.index, plot_frame["I_N"],
              color="#17becf", linewidth=1.2, label="Neutral current")
    axis.set_ylabel("Current (A)")
    axis.legend(loc="upper left", fontsize=8, ncol=2, framealpha=0.9)

    # The ratio is inherently noisy, so it sits behind the two current traces.
    ratio_axis = axis.twinx()
    ratio_axis.grid(False)
    ratio_axis.set_zorder(axis.get_zorder() - 1)
    axis.patch.set_visible(False)
    ratio_axis.plot(plot_frame.index, plot_frame["neutral_pct"],
                    color=UNBALANCE_COLOUR, linewidth=0.8, alpha=0.45)
    ratio_axis.axhline(thresholds.neutral_limit, color="#d62728",
                       linewidth=1.0, linestyle=":")
    ratio_axis.set_ylabel("Neutral / mean phase current (%)", color=UNBALANCE_COLOUR)
    ratio_axis.tick_params(axis="y", labelcolor=UNBALANCE_COLOUR)
    ratio_axis.set_ylim(bottom=0)

    axis.set_title(
        f"{name} — neutral current (dotted line = {thresholds.neutral_limit:g}% of phase current)"
    )
    _time_axis(axis, plot_frame)
    figure.autofmt_xdate(rotation=0, ha="center")
    return _save(figure, path)


def plot_comparison(summary: pd.DataFrame, thresholds: Thresholds, path: Path) -> Path:
    """Rank every DT so the worst offender is obvious.

    Both panels share the ranked order, worst at the top. The percentage alone
    would be misleading: a lightly loaded DT can show a huge percentage off a
    1 A difference, so the amps panel sits beside it to settle which DTs
    actually have load worth moving.

    ``summary`` arrives already ranked worst-first; reversing it puts the worst
    DT at the top of a horizontal bar chart.
    """
    ordered = summary.iloc[::-1]
    height = max(3.2, 0.5 * len(ordered) + 2.2)
    figure, (pct_axis, amp_axis) = plt.subplots(
        1, 2, figsize=(12, height), sharey=True,
        gridspec_kw={"width_ratios": [1.5, 1.0], "wspace": 0.06},
    )

    positions = np.arange(len(ordered))
    colours = [VERDICT_COLOURS.get(v, "#999999") for v in ordered["verdict"]]

    pct_bars = pct_axis.barh(positions, ordered["avg_unbal_pct"], color=colours, height=0.6)
    pct_axis.set_yticks(positions)
    pct_axis.set_yticklabels(ordered["dt"])
    pct_axis.set_xlabel("Average current unbalance (%)")
    pct_axis.set_title("Unbalance", fontsize=10)

    for limit, colour, label in (
        (thresholds.watch, "#d4a017", f"WATCH {thresholds.watch:g}%"),
        (thresholds.high, "#ff7f0e", f"HIGH {thresholds.high:g}%"),
        (thresholds.severe, "#d62728", f"SEVERE {thresholds.severe:g}%"),
    ):
        pct_axis.axvline(limit, color=colour, linewidth=1.1, linestyle=":", label=label)

    pct_max = max(float(np.nanmax(ordered["avg_unbal_pct"])), thresholds.severe, 1.0)
    for bar, value, verdict in zip(pct_bars, ordered["avg_unbal_pct"], ordered["verdict"]):
        if np.isfinite(value):
            pct_axis.text(
                bar.get_width() + pct_max * 0.02,
                bar.get_y() + bar.get_height() / 2,
                f"{value:.1f}%  {verdict}", va="center", fontsize=8,
            )
    pct_axis.set_xlim(0, pct_max * 1.45)

    amp_bars = amp_axis.barh(positions, ordered["mean_spread_a"], color=colours, height=0.6)
    amp_axis.set_xlabel("Mean phase spread (A)")
    amp_axis.set_title("Load actually out of balance", fontsize=10)
    amp_axis.axvline(
        thresholds.min_spread_a, color="#555555", linewidth=1.1, linestyle="--",
        label=f"min spread {thresholds.min_spread_a:g} A",
    )

    amp_max = max(float(np.nanmax(ordered["mean_spread_a"])), thresholds.min_spread_a, 1.0)
    for bar, value in zip(amp_bars, ordered["mean_spread_a"]):
        if np.isfinite(value):
            amp_axis.text(
                bar.get_width() + amp_max * 0.02,
                bar.get_y() + bar.get_height() / 2,
                f"{value:.1f} A", va="center", fontsize=8,
            )
    amp_axis.set_xlim(0, amp_max * 1.3)

    # One shared legend below both panels, clear of the bar labels.
    handles = pct_axis.get_legend_handles_labels()
    extra = amp_axis.get_legend_handles_labels()
    figure.legend(
        handles[0] + extra[0], handles[1] + extra[1],
        loc="lower center", ncol=4, fontsize=8, frameon=False,
        bbox_to_anchor=(0.5, -0.02),
    )
    figure.suptitle("Distribution transformers ranked worst first", fontsize=12)
    return _save(figure, path)
