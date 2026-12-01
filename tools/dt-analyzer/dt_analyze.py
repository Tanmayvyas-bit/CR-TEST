#!/usr/bin/env python3
"""Find imbalanced distribution transformers in logged telemetry.

    python dt_analyze.py "DT data.xlsx"
    python dt_analyze.py ./exports -o reports --slot 30min --high 15

For every DT it writes a 24 hour profile chart, a day-wise chart, a full
timeseries, the hour-by-hour and day-by-day tables, and the list of time slots
where the load actually went out of balance. Run with --inspect first if you
are unsure the columns were read correctly.
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

import pandas as pd

from dtanalyzer import loader, metrics, plots, report, slots


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="dt_analyze.py",
        description="Analyse R/Y/B phase imbalance in DT telemetry.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Inputs may be CSV files, Excel workbooks, or directories of either.\n"
            "Each Excel worksheet is treated as a separate DT."
        ),
    )
    parser.add_argument("inputs", nargs="+", help="CSV/Excel files or directories")
    parser.add_argument(
        "-o", "--out", default="dt_analysis_out",
        help="output directory (default: dt_analysis_out)",
    )
    parser.add_argument("--sheet", help="read only this worksheet from Excel inputs")
    parser.add_argument("--map", dest="column_map", help="JSON file overriding column detection")

    thresholds = parser.add_argument_group("thresholds")
    thresholds.add_argument("--watch", type=float, default=10.0,
                            help="current unbalance %% for WATCH (default: 10)")
    thresholds.add_argument("--high", type=float, default=20.0,
                            help="current unbalance %% for HIGH, also the slot trigger (default: 20)")
    thresholds.add_argument("--severe", type=float, default=35.0,
                            help="current unbalance %% for SEVERE (default: 35)")
    thresholds.add_argument("--min-load", type=float, default=1.0,
                            help="ignore readings below this mean phase current in A (default: 1.0)")
    thresholds.add_argument("--min-spread", type=float, default=5.0,
                            help="below this mean phase spread in A a DT is reported as LOW LOAD "
                                 "rather than imbalanced (default: 5.0)")
    thresholds.add_argument("--voltage-limit", type=float, default=3.0,
                            help="voltage unbalance %% limit (default: 3)")
    thresholds.add_argument("--neutral-limit", type=float, default=20.0,
                            help="neutral current %% of phase current limit (default: 20)")

    quality = parser.add_argument_group("data quality")
    quality.add_argument("--max-current", type=float, default=1000.0,
                         help="discard current readings above this many A (default: 1000)")
    quality.add_argument("--min-voltage", type=float, default=50.0,
                         help="discard voltage readings below this many V (default: 50)")
    quality.add_argument("--max-voltage", type=float, default=500.0,
                         help="discard voltage readings above this many V (default: 500)")
    quality.add_argument("--spike-factor", type=float, default=20.0,
                         help="discard readings above this multiple of the column's 99th "
                              "percentile; 0 disables the test (default: 20)")

    shaping = parser.add_argument_group("slot detection")
    shaping.add_argument("--slot", default="15min",
                         help="slot width, e.g. 5min, 15min, 1h (default: 15min)")
    shaping.add_argument("--min-duration", type=float, default=15.0,
                         help="discard imbalance windows shorter than this many minutes (default: 15)")
    shaping.add_argument("--top-slots", type=int, default=12,
                         help="how many worst slots to print per DT (default: 12)")

    output = parser.add_argument_group("output")
    output.add_argument("--inspect", action="store_true",
                        help="print the detected columns for each input and exit")
    output.add_argument("--no-plots", action="store_true", help="skip chart generation")
    output.add_argument("--dump-readings", action="store_true",
                        help="also write every reading with its computed metrics")
    return parser


def safe_name(name: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", name).strip("._-")
    return cleaned or "dt"


def thresholds_from(args: argparse.Namespace) -> metrics.Thresholds:
    return metrics.Thresholds(
        watch=args.watch,
        high=args.high,
        severe=args.severe,
        min_load_a=args.min_load,
        min_spread_a=args.min_spread,
        voltage_limit=args.voltage_limit,
        neutral_limit=args.neutral_limit,
        max_current_a=args.max_current,
        min_voltage_v=args.min_voltage,
        max_voltage_v=args.max_voltage,
        spike_factor=args.spike_factor,
    )


def analyse_dataset(
    dataset: loader.Dataset,
    limits: metrics.Thresholds,
    args: argparse.Namespace,
    out_dir: Path,
) -> tuple[dict, str]:
    """Analyse one DT, write its files, and return its summary row and report text."""
    frame, cleaning = metrics.compute(dataset, limits)
    if frame.empty:
        raise ValueError("every reading was discarded as implausible")

    profile = metrics.hourly_profile(frame, limits)
    daily = metrics.daily_summary(frame, limits)
    slot_table = slots.slot_table(frame, args.slot)
    windows = slots.imbalance_windows(slot_table, limits, args.slot, args.min_duration)
    recurring = slots.recurring_slots(slot_table, limits)
    row = metrics.summarise(dataset, frame, limits, cleaning)

    dt_dir = out_dir / safe_name(dataset.name)
    written: list[Path] = [
        report.write_csv(profile, dt_dir / "hourly_profile.csv"),
        report.write_csv(daily, dt_dir / "daywise.csv"),
        report.write_csv(windows, dt_dir / "imbalance_slots.csv"),
        report.write_csv(recurring, dt_dir / "recurring_slots.csv"),
    ]
    if args.dump_readings:
        dump = frame.reset_index()
        written.append(report.write_csv(dump, dt_dir / "readings_with_metrics.csv"))

    if not args.no_plots:
        written.append(
            plots.plot_24h_profile(profile, limits, dataset.name, dt_dir / "01_24h_profile.png")
        )
        written.append(
            plots.plot_daywise(daily, limits, dataset.name, dt_dir / "02_daywise.png")
        )
        written.append(
            plots.plot_timeseries(frame, windows, limits, dataset.name, dt_dir / "03_timeseries.png")
        )
        if dataset.columns.has_all_phase_voltages():
            written.append(
                plots.plot_voltage(frame, limits, dataset.name, dt_dir / "04_voltage.png")
            )
        if "I_N" in frame:
            written.append(
                plots.plot_neutral(frame, limits, dataset.name, dt_dir / "05_neutral.png")
            )

    text = report.dataset_report(
        dataset.name, dataset.source, row, profile, daily, windows, limits, written,
        cleaning.describe(),
    )
    return row, text


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)

    try:
        datasets, skipped = loader.load_inputs(args.inputs, args.column_map, args.sheet)
    except Exception as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    for source, reason in skipped:
        print(f"warning: skipped {source}: {reason}", file=sys.stderr)

    if not datasets:
        print("error: no readable DT data found in the given inputs", file=sys.stderr)
        return 2

    if args.inspect:
        for dataset in datasets:
            print(f"\n--- {dataset.name}  ({dataset.source}, {dataset.rows:,} rows)")
            print(dataset.columns.describe())
        return 0

    limits = thresholds_from(args)
    out_dir = Path(args.out).expanduser()
    out_dir.mkdir(parents=True, exist_ok=True)

    rows: list[dict] = []
    sections: list[str] = []
    for dataset in datasets:
        if dataset.rows < 2:
            print(f"warning: skipped {dataset.name}: fewer than 2 usable rows", file=sys.stderr)
            continue
        try:
            row, text = analyse_dataset(dataset, limits, args, out_dir)
        except Exception as exc:  # one bad DT must not sink the whole batch
            print(f"warning: skipped {dataset.name}: {exc}", file=sys.stderr)
            continue
        rows.append(row)
        sections.append(text)

    if not rows:
        print("error: no dataset had enough rows to analyse", file=sys.stderr)
        return 2

    summary = metrics.rank(pd.DataFrame(rows))
    summary_path = report.write_csv(summary, out_dir / "summary.csv")

    comparison_path = None
    if not args.no_plots and len(summary) > 1:
        comparison_path = plots.plot_comparison(summary, limits, out_dir / "00_dt_comparison.png")

    header = [
        "",
        "DT IMBALANCE SUMMARY  (ranked worst first)",
        "",
        report.summary_table(summary),
        "",
        f"thresholds: WATCH {limits.watch:g}% | HIGH {limits.high:g}% | "
        f"SEVERE {limits.severe:g}% | min load {limits.min_load_a:g} A | "
        f"min spread {limits.min_spread_a:g} A | slot {args.slot}",
        "'bad rdgs' counts readings discarded as physically implausible.",
        "LOW LOAD = unbalance percentage is real but the phases differ by "
        "less than the min spread, so there is nothing worth shifting.",
    ]
    document = "\n".join(header + ["", *sections])

    footer = ["", f"summary table : {summary_path}"]
    if comparison_path:
        footer.append(f"comparison    : {comparison_path}")
    footer.append(f"full report   : {out_dir / 'report.txt'}")

    (out_dir / "report.txt").write_text(document + "\n".join(footer) + "\n", encoding="utf-8")
    print(document)
    print("\n".join(footer))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
