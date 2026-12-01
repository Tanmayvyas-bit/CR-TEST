"""Console tables and on-disk report files.

Tables are formatted by hand rather than with a dependency, so the tool needs
nothing beyond pandas and matplotlib.
"""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pandas as pd

from .loader import PHASES
from .metrics import Thresholds


def _cell(value, decimals: int = 1) -> str:
    if value is None or value == "":
        return "-"
    if isinstance(value, (int, np.integer)):
        return str(int(value))
    if isinstance(value, (float, np.floating)):
        return "-" if not np.isfinite(value) else f"{value:.{decimals}f}"
    if isinstance(value, pd.Timestamp):
        return value.strftime("%Y-%m-%d %H:%M")
    return str(value)


def render_table(rows: list[list[str]], headers: list[str], align_right: set[int] | None = None) -> str:
    """Render a plain-text table with padded columns."""
    align_right = align_right or set()
    widths = [len(h) for h in headers]
    for row in rows:
        for index, cell in enumerate(row):
            widths[index] = max(widths[index], len(cell))

    def line(cells: list[str]) -> str:
        parts = []
        for index, cell in enumerate(cells):
            parts.append(cell.rjust(widths[index]) if index in align_right
                         else cell.ljust(widths[index]))
        return "  ".join(parts).rstrip()

    divider = "  ".join("-" * width for width in widths)
    return "\n".join([line(headers), divider, *(line(row) for row in rows)])


def summary_table(summary: pd.DataFrame) -> str:
    """The headline table: which DT is imbalanced, worst first."""
    headers = [
        "rank", "DT", "verdict", "avg unbal%", "p95%", "max%",
        "time>HIGH%", "spread A", "I_R", "I_Y", "I_B", "heavy", "light", "days", "bad rdgs",
    ]
    rows = []
    for position, (_, row) in enumerate(summary.iterrows(), start=1):
        rows.append([
            str(position),
            _cell(row["dt"]),
            _cell(row["verdict"]),
            _cell(row["avg_unbal_pct"]),
            _cell(row["p95_unbal_pct"]),
            _cell(row["max_unbal_pct"]),
            _cell(row["pct_time_over_high"]),
            _cell(row["mean_spread_a"], 1),
            *[_cell(row[f"I_{p}_mean_a"], 1) for p in PHASES],
            _cell(row["heaviest_phase"]),
            _cell(row["lightest_phase"]),
            _cell(row["days"]),
            _cell(row.get("discarded_readings", 0)),
        ])
    numeric = {3, 4, 5, 6, 7, 8, 9, 10, 13, 14}
    return render_table(rows, headers, align_right={0} | numeric)


def windows_table(windows: pd.DataFrame, limit: int = 12) -> str:
    """The imbalance time slots, worst first."""
    if windows.empty or "unbal_mean_pct" not in windows:
        return "  no window exceeded the HIGH unbalance limit"

    ordered = windows.sort_values("unbal_mean_pct", ascending=False).head(limit)
    headers = [
        "from", "to", "mins", "severity", "unbal%", "peak%",
        "I_R", "I_Y", "I_B", "heavy", "light", "suggested action",
    ]
    rows = []
    for _, row in ordered.iterrows():
        start = pd.Timestamp(row["start"])
        end = pd.Timestamp(row["end"])
        # Spell out the date on the end too when the window runs past midnight.
        end_text = (
            end.strftime("%H:%M") if end.date() == start.date()
            else end.strftime("%d %b %H:%M")
        )
        rows.append([
            start.strftime("%d %b %H:%M"),
            end_text,
            _cell(row["duration_min"], 0),
            _cell(row["severity"]),
            _cell(row["unbal_mean_pct"]),
            _cell(row["unbal_peak_pct"]),
            *[_cell(row[f"I_{p}_a"], 1) for p in PHASES],
            _cell(row["heaviest_phase"]),
            _cell(row["lightest_phase"]),
            _cell(row["action"]),
        ])
    return render_table(rows, headers, align_right={2, 4, 5, 6, 7, 8})


def worst_hours_table(profile: pd.DataFrame, top: int = 6) -> str:
    """The hours of the day that are habitually worst."""
    with_readings = profile[profile["readings"] > 0]
    usable = with_readings.dropna(subset=["unbal_mean_pct"])
    if usable.empty:
        return "  no hour had enough load to measure unbalance"

    # Hours that were logged but carried no measurable load cannot have an
    # unbalance percentage. Say so, rather than leaving them out silently.
    unloaded = sorted(
        int(h) for h in with_readings.loc[
            with_readings["unbal_mean_pct"].isna(), "hour"
        ]
    )

    ordered = usable.sort_values("unbal_mean_pct", ascending=False).head(top)
    headers = ["hour", "unbal mean%", "unbal p95%", "I_R", "I_Y", "I_B", "verdict"]
    rows = []
    for _, row in ordered.iterrows():
        hour = int(row["hour"])
        rows.append([
            f"{hour:02d}:00-{(hour + 1) % 24:02d}:00",
            _cell(row["unbal_mean_pct"]),
            _cell(row["unbal_p95_pct"]),
            *[_cell(row[f"I_{p}_mean_a"], 1) for p in PHASES],
            _cell(row["verdict"]),
        ])
    table = render_table(rows, headers, align_right={1, 2, 3, 4, 5})
    if unloaded:
        hours = ", ".join(f"{h:02d}:00" for h in unloaded)
        table += f"\n  (no measurable load, so no unbalance figure, at: {hours})"
    return table


def dataset_report(
    name: str,
    source: str,
    row: dict,
    profile: pd.DataFrame,
    daily: pd.DataFrame,
    windows: pd.DataFrame,
    thresholds: Thresholds,
    written: list[Path],
    cleaning_note: str = "",
) -> str:
    """The per-DT section, used for both the console and report.txt."""
    verdict_note = ""
    if row["verdict"] == "LOW LOAD":
        verdict_note = (
            f"  (phases differ by only {_cell(row['mean_spread_a'], 1)} A on average, "
            f"under the {thresholds.min_spread_a:g} A floor)"
        )

    lines = [
        f"{'=' * 78}",
        f"DT: {name}   (source: {source})",
        f"{'=' * 78}",
        f"  readings        : {row['readings']:,} over {row['days']} day(s), "
        f"{_cell(row['span_hours'], 1)} h",
        f"  window          : {_cell(row['first_reading'])}  ->  {_cell(row['last_reading'])}",
        f"  data quality    : {cleaning_note or 'not checked'}",
        f"  verdict         : {row['verdict']}{verdict_note}",
        f"  current unbal   : mean {_cell(row['avg_unbal_pct'])}%, "
        f"p95 {_cell(row['p95_unbal_pct'])}%, max {_cell(row['max_unbal_pct'])}%",
        f"  time over HIGH  : {_cell(row['pct_time_over_high'])}% of loaded readings "
        f"(limit {thresholds.high:g}%)",
        f"  phase currents  : "
        + ", ".join(f"{p}={_cell(row[f'I_{p}_mean_a'], 2)} A" for p in PHASES)
        + f"   (heaviest {row['heaviest_phase']}, lightest {row['lightest_phase']})",
        f"  current spread  : mean {_cell(row['mean_spread_a'], 2)} A, "
        f"max {_cell(row['max_spread_a'], 2)} A",
    ]

    if "neutral_mean_pct" in row:
        lines.append(
            f"  neutral current : mean {_cell(row['neutral_mean_pct'])}% of phase current, "
            f"max {_cell(row['neutral_max_pct'])}% (limit {thresholds.neutral_limit:g}%)"
        )
    if "v_unbal_mean_pct" in row:
        lines.append(
            f"  voltage unbal   : mean {_cell(row['v_unbal_mean_pct'], 2)}%, "
            f"max {_cell(row['v_unbal_max_pct'], 2)}%, "
            f"{_cell(row['v_over_limit_pct_time'])}% of time over "
            f"{thresholds.voltage_limit:g}%"
        )

    lines += ["", "  Worst hours of the day", worst_hours_table(profile)]
    lines += [
        "",
        f"  Imbalance time slots ({len(windows)} found)",
        windows_table(windows),
    ]

    if not daily.empty:
        lines += ["", "  Day-wise"]
        headers = ["date", "unbal mean%", "unbal max%", "time>HIGH%",
                   "I_R", "I_Y", "I_B", "heavy", "light", "verdict"]
        rows = []
        for _, day in daily.iterrows():
            rows.append([
                pd.Timestamp(day["date"]).strftime("%Y-%m-%d"),
                _cell(day["unbal_mean_pct"]),
                _cell(day["unbal_max_pct"]),
                _cell(day["pct_time_over_high"]),
                *[_cell(day[f"I_{p}_mean_a"], 1) for p in PHASES],
                _cell(day["heaviest_phase"]),
                _cell(day["lightest_phase"]),
                _cell(day["verdict"]),
            ])
        lines.append(render_table(rows, headers, align_right={1, 2, 3, 4, 5, 6}))

    if written:
        lines += ["", "  Files"]
        lines += [f"    {path}" for path in written]
    return "\n".join(lines)


def write_csv(frame: pd.DataFrame, path: Path) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    frame.to_csv(path, index=False)
    return path
