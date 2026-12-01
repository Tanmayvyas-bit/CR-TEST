"""Load DT telemetry files and map their columns onto R/Y/B phases.

A "dataset" is one distribution transformer's telemetry. One CSV file is one
dataset; one Excel workbook contributes one dataset per worksheet, so a
5-sheet workbook of 5 DTs is loaded as 5 datasets.

Column detection handles both the compact schema the DTMS firmware exports
(``v1(V)``, ``i2(A)``, ``p3(W)``, ``i_n(A)``) and verbose spellings
(``Phase R Current (A)``, ``Y_Voltage``, ``Neutral Current``). Pass an explicit
mapping file when a column cannot be detected.
"""

from __future__ import annotations

import json
import re
from dataclasses import dataclass, field
from pathlib import Path

import pandas as pd

# Phase order used everywhere downstream. Matches the PZEM meter addresses in
# the firmware: 0x01 = R, 0x02 = Y, 0x03 = B, 0x04 = Neutral.
PHASES: tuple[str, str, str] = ("R", "Y", "B")

NEUTRAL = "N"

CSV_SUFFIXES = {".csv", ".txt", ".tsv"}
EXCEL_SUFFIXES = {".xlsx", ".xlsm", ".xls"}

# Quantities we care about, and the words that identify them. Order matters:
# "pf" must be tested before "power", and "kwh" before "watt".
_QUANTITY_WORDS: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("pf", ("pf", "powerfactor")),
    ("frequency", ("frequency", "freq", "hz")),
    ("energy", ("energy", "kwh", "wh", "units")),
    ("voltage", ("voltage", "volt", "volts", "v")),
    ("current", ("current", "amps", "amp", "amperes", "a", "i")),
    ("power", ("power", "watts", "watt", "kw", "load", "w", "p")),
)

# Compact names such as v1, i_n, pf3, e1kWh, IR, IY, IB.
_COMPACT = re.compile(
    r"^(pf|v|i|p|e|f)"                                  # quantity letter(s)
    r"([1234rybn])"                                     # phase token
    r"(?:v|a|w|kw|wh|kwh|hz|amps?|volts?|watts?)?$"     # optional trailing unit
)

_PHASE_TOKENS: dict[str, str] = {
    "1": "R", "r": "R", "red": "R", "phaser": "R", "rphase": "R",
    "2": "Y", "y": "Y", "yellow": "Y", "phasey": "Y", "yphase": "Y",
    "3": "B", "b": "B", "blue": "B", "phaseb": "B", "bphase": "B",
    "4": NEUTRAL, "n": NEUTRAL, "neutral": NEUTRAL,
}

_TIMESTAMP_NAMES = {
    "timestamp", "time", "datetime", "datetimestamp", "date", "ts", "t",
    "readingtime", "recordedat", "createdat", "logtime", "devicetime",
}

_UNIT_IN_PARENS = re.compile(r"\(([^)]*)\)\s*$")


class ColumnDetectionError(RuntimeError):
    """Raised when a file has no usable timestamp or no usable phase currents."""


def _column_list(frame: pd.DataFrame, limit: int = 12) -> str:
    """Column names for an error message, truncated so it stays readable."""
    names = [str(c) for c in frame.columns]
    shown = ", ".join(names[:limit])
    return shown if len(names) <= limit else f"{shown}, ... (+{len(names) - limit} more)"


@dataclass
class ColumnMap:
    """Which source column holds which quantity for which phase."""

    timestamp: str
    voltage: dict[str, str] = field(default_factory=dict)
    current: dict[str, str] = field(default_factory=dict)
    power: dict[str, str] = field(default_factory=dict)
    energy: dict[str, str] = field(default_factory=dict)
    pf: dict[str, str] = field(default_factory=dict)
    neutral_current: str | None = None

    def has_all_phase_currents(self) -> bool:
        return all(p in self.current for p in PHASES)

    def has_all_phase_voltages(self) -> bool:
        return all(p in self.voltage for p in PHASES)

    def describe(self) -> str:
        lines = [f"timestamp        : {self.timestamp}"]
        for label, mapping in (
            ("current (A)", self.current),
            ("voltage (V)", self.voltage),
            ("power (W)", self.power),
            ("energy (kWh)", self.energy),
            ("power factor", self.pf),
        ):
            if mapping:
                shown = ", ".join(f"{p}={mapping[p]}" for p in PHASES if p in mapping)
                lines.append(f"{label:<17}: {shown}")
        lines.append(f"neutral current  : {self.neutral_current or '(not present)'}")
        return "\n".join(lines)


@dataclass
class Dataset:
    """One DT's telemetry, with its columns renamed to canonical names."""

    name: str
    source: str
    frame: pd.DataFrame
    columns: ColumnMap

    @property
    def rows(self) -> int:
        return len(self.frame)


def _split_unit(name: str) -> str:
    """Drop a trailing parenthesised unit: ``"v1(V)"`` -> ``"v1"``."""
    match = _UNIT_IN_PARENS.search(name)
    return name[: match.start()].strip() if match else name.strip()


def _squash(text: str) -> str:
    return re.sub(r"[^a-z0-9]", "", text.lower())


def _tokens(text: str) -> list[str]:
    return [t.lower() for t in re.split(r"[^A-Za-z0-9]+", text) if t]


def _classify(column: str) -> tuple[str, str] | None:
    """Return ``(quantity, phase)`` for a column name, or None if unrecognised."""
    base = _split_unit(str(column))

    compact = _COMPACT.fullmatch(_squash(base))
    if compact:
        quantity = {
            "pf": "pf", "v": "voltage", "i": "current",
            "p": "power", "e": "energy", "f": "frequency",
        }[compact.group(1)]
        return quantity, _PHASE_TOKENS[compact.group(2)]

    tokens = _tokens(base)
    if not tokens:
        return None

    quantity = next(
        (name for name, words in _QUANTITY_WORDS if any(t in words for t in tokens)),
        None,
    )
    phase = next((_PHASE_TOKENS[t] for t in tokens if t in _PHASE_TOKENS), None)
    if quantity and phase:
        return quantity, phase
    return None


def _find_timestamp(frame: pd.DataFrame) -> str | None:
    for column in frame.columns:
        if _squash(_split_unit(str(column))) in _TIMESTAMP_NAMES:
            return str(column)

    # Fall back to a column whose values parse as dates. Numeric columns are
    # excluded: pandas will happily read a current of 1.0 A as a nanosecond
    # epoch, which would hijack a current column as the timestamp and then
    # report the real problem as a missing phase.
    for column in frame.columns:
        values = frame[column]
        if pd.api.types.is_numeric_dtype(values):
            continue
        sample = values.dropna().head(20)
        if sample.empty:
            continue
        parsed = pd.to_datetime(sample, errors="coerce", format="mixed")
        if parsed.notna().all() and parsed.dt.year.between(1990, 2100).all():
            return str(column)
    return None


def detect_columns(frame: pd.DataFrame, override: dict | None = None) -> ColumnMap:
    """Work out which column is which, honouring any explicit override."""
    override = override or {}

    timestamp = override.get("timestamp") or _find_timestamp(frame)
    if not timestamp:
        # A workbook of DT data often carries an asset or master sheet beside
        # the telemetry. Say which case this is instead of only naming the
        # missing timestamp, so an expected skip is not mistaken for a failure.
        looks_like_telemetry = any(
            (_classify(str(c)) or ("", ""))[0] == "current" for c in frame.columns
        )
        problem = (
            "no timestamp column found"
            if looks_like_telemetry
            else "not telemetry: no timestamp or phase current columns"
        )
        raise ColumnDetectionError(
            f"{problem}; name the time column 'timestamp' or pass one with "
            f"--map (columns seen: {_column_list(frame)})"
        )

    mapping = ColumnMap(timestamp=str(timestamp))
    for column in frame.columns:
        if str(column) == str(timestamp):
            continue
        hit = _classify(str(column))
        if not hit:
            continue
        quantity, phase = hit
        if quantity == "current" and phase == NEUTRAL:
            mapping.neutral_current = str(column)
        elif phase in PHASES and quantity in {"voltage", "current", "power", "energy", "pf"}:
            getattr(mapping, quantity).setdefault(phase, str(column))

    # Explicit overrides win over detection.
    for quantity in ("voltage", "current", "power", "energy", "pf"):
        for phase, column in (override.get(quantity) or {}).items():
            getattr(mapping, quantity)[phase.upper()] = column
    if override.get("neutral_current"):
        mapping.neutral_current = override["neutral_current"]

    if not mapping.has_all_phase_currents():
        missing = [p for p in PHASES if p not in mapping.current]
        found = (
            ", ".join(f"{p}={mapping.current[p]}" for p in PHASES if p in mapping.current)
            or "none"
        )
        raise ColumnDetectionError(
            f"no phase current column found for {', '.join(missing)} "
            f"(found: {found}); columns seen: {_column_list(frame)}"
        )
    return mapping


def canonicalise(frame: pd.DataFrame, columns: ColumnMap) -> pd.DataFrame:
    """Return a numeric, time-indexed frame with canonical column names.

    Canonical names are ``I_R``/``I_Y``/``I_B``, ``V_R``/..., ``P_R``/...,
    ``E_R``/..., ``PF_R``/..., and ``I_N``.
    """
    out = pd.DataFrame(index=range(len(frame)))

    timestamps = pd.to_datetime(frame[columns.timestamp], errors="coerce", format="mixed")
    out["timestamp"] = timestamps.to_numpy()

    for prefix, mapping in (
        ("I", columns.current),
        ("V", columns.voltage),
        ("P", columns.power),
        ("E", columns.energy),
        ("PF", columns.pf),
    ):
        for phase in PHASES:
            source = mapping.get(phase)
            if source is not None:
                out[f"{prefix}_{phase}"] = pd.to_numeric(
                    frame[source], errors="coerce"
                ).to_numpy()

    if columns.neutral_current:
        out["I_N"] = pd.to_numeric(
            frame[columns.neutral_current], errors="coerce"
        ).to_numpy()

    out = out.dropna(subset=["timestamp"])
    out = out.sort_values("timestamp").set_index("timestamp")
    return out[~out.index.duplicated(keep="last")]


def _read_csv(path: Path) -> pd.DataFrame:
    separator = "\t" if path.suffix.lower() == ".tsv" else None
    return pd.read_csv(path, sep=separator, engine="python")


def _dataset_from_frame(
    name: str, source: str, raw: pd.DataFrame, override: dict | None
) -> Dataset:
    raw = raw.dropna(axis=1, how="all")
    raw.columns = [str(c).strip() for c in raw.columns]
    columns = detect_columns(raw, override)
    return Dataset(name=name, source=source, frame=canonicalise(raw, columns), columns=columns)


def load_path(
    path: Path, override: dict | None = None, sheet: str | None = None
) -> tuple[list[Dataset], list[tuple[str, str]]]:
    """Load every dataset held in one file.

    Returns the datasets plus ``(source, reason)`` pairs for anything skipped.
    Workbooks routinely mix an asset or master sheet in with the telemetry, so a
    sheet that cannot be read is reported and stepped over rather than being
    allowed to abort its siblings.
    """
    suffix = path.suffix.lower()

    if suffix in EXCEL_SUFFIXES:
        sheets = pd.read_excel(path, sheet_name=sheet if sheet else None)
        if isinstance(sheets, pd.DataFrame):  # a single named sheet was requested
            sheets = {sheet: sheets}

        datasets: list[Dataset] = []
        skipped: list[tuple[str, str]] = []
        for sheet_name, raw in sheets.items():
            label = f"{path.name}[{sheet_name}]"
            if raw.empty:
                skipped.append((label, "sheet is empty"))
                continue
            try:
                datasets.append(
                    _dataset_from_frame(
                        name=str(sheet_name), source=label, raw=raw, override=override
                    )
                )
            except Exception as exc:
                skipped.append((label, str(exc)))
        return datasets, skipped

    if suffix in CSV_SUFFIXES:
        return [_dataset_from_frame(path.stem, path.name, _read_csv(path), override)], []

    raise ColumnDetectionError(f"unsupported file type: {path.name}")


def load_inputs(
    inputs: list[str], override_file: str | None = None, sheet: str | None = None
) -> tuple[list[Dataset], list[tuple[str, str]]]:
    """Load every dataset from the given files and directories.

    Returns the datasets plus a list of ``(source, reason)`` pairs for inputs
    that could not be read, so the caller can report them without aborting.
    """
    override = json.loads(Path(override_file).read_text()) if override_file else None

    paths: list[Path] = []
    for item in inputs:
        path = Path(item).expanduser()
        if path.is_dir():
            paths.extend(
                sorted(
                    p for p in path.iterdir()
                    if p.suffix.lower() in CSV_SUFFIXES | EXCEL_SUFFIXES
                    and not p.name.startswith("~$")
                )
            )
        else:
            paths.append(path)

    datasets: list[Dataset] = []
    skipped: list[tuple[str, str]] = []
    for path in paths:
        if not path.exists():
            skipped.append((str(path), "file not found"))
            continue
        try:
            loaded, sheet_skips = load_path(path, override, sheet)
        except Exception as exc:  # unreadable file, bad password, wrong format
            skipped.append((path.name, str(exc)))
            continue
        skipped.extend(sheet_skips)
        if not loaded and not sheet_skips:
            skipped.append((path.name, "no usable rows"))
        datasets.extend(loaded)

    # Disambiguate datasets that ended up with the same name.
    seen: dict[str, int] = {}
    for dataset in datasets:
        count = seen.get(dataset.name, 0)
        seen[dataset.name] = count + 1
        if count:
            dataset.name = f"{dataset.name}_{count + 1}"

    return datasets, skipped
