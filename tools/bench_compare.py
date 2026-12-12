#!/usr/bin/env python3
"""Compare benchmark runs of two builds.

rextest mode reads the CSV files of rextest_benchmark_all, one file per run, and gives a verdict for
each benchmark from the per-run means of build A and build B.

counters mode reads the per-frame counters CSV files that perf.counters_csv writes, one file per
run, checks the run info file beside each, and gives a frame time verdict from a window of each run.
"""

from __future__ import annotations

import argparse
import bisect
import csv
import glob
import itertools
import math
import os
import statistics
import sys
from collections import defaultdict
from dataclasses import dataclass, field

# Columns that must be equal in every run, compared when every file has them
IDENTITY_COLUMNS = (
    "config",
    "compiler",
    "os",
    "os_version",
    "os_build",
    "arch",
    "arch_norm",
    "cpu",
    "logical_cores",
    "memory_mb",
    "power_source",
    "priority",
)
# Columns whose difference prints a warning only
WARN_COLUMNS = ("power_profile", "cpu_governor")
# Columns that differ between two builds by design. sdk_version holds the commit of a dev build.
NEVER_COMPARED_COLUMNS = ("commit", "commit_dirty", "sdk_version", "run_utc")
# Columns that may differ between A and B but must hold one value inside each side
BUILD_COLUMNS = ("commit", "commit_dirty")
# Columns of one benchmark, every other column describes the run
BENCHMARK_COLUMNS = frozenset(
    (
        "schema",
        "test_case",
        "benchmark",
        "samples",
        "iterations",
        "mean_ns",
        "mean_low_ns",
        "mean_high_ns",
        "std_dev_ns",
        "outlier_variance",
        "outliers_low_severe",
        "outliers_high_severe",
    )
)

MIN_RUNS = 5
MAX_RUNS = 12
BASELINE_TOLERANCE = 0.10
MAX_OUTLIER_VARIANCE = 0.5
FASTER_RATIO = 0.95
SLOWER_RATIO = 1.05

# Run info keys that must be equal in every counters run. A key a run lacks is compared as absent.
COUNTERS_IDENTITY_KEYS = (
    "backend",
    "render_path",
    "gpu",
    "vendor_id",
    "device_id",
    "driver_id",
    "driver_name",
    "driver_info",
    "driver_version",
    "api_version",
    "present_mode",
    "sync_interval",
    "tearing",
    "surface_px",
    "sdl_video_driver",
)
# Run info keys that differ by design. build is compared on its platform and configuration only.
COUNTERS_NEVER_COMPARED_KEYS = ("schema", "start_utc", "gauges")
# Run info keys whose difference prints a warning only
COUNTERS_WARN_KEYS = ("gpu_timing",)
BUILD_KEY = "build"
BUILD_PREFIX = "build: rexglue-v"
SETTING_PREFIX = "setting."
# A path or free text setting, written without its value
REDACTED = "<set>"
DEFAULT_VALUE = "(default)"
ABSENT_VALUE = "(absent)"
FRAME_INDEX = "frame_index"
FRAME_TIME = "frame_time_us"
# Counters whose per-frame median must be equal for A and B, so both ran the same scene
WORKLOAD_COUNTERS = ("draw_calls", "vertices_processed")
FRAME_TIME_FASTER_RATIO = 0.98
FRAME_TIME_SLOWER_RATIO = 1.02
FRAME_TIME_P99_RATIO = 1.05
# median, p95, p99 and max are taken in the window, except max of a gauge. total and last take
# every row from frame 0.
METRIC_KINDS = ("median", "p95", "p99", "max", "total", "last")
# Whole-run figures printed when the counter exists. Misses and creations cluster in the first
# seconds, so their windowed median is 0.
DEFAULT_RUN_METRICS = (
    ("total", "pipeline_cache_misses"),
    ("total", "pipelines_created_on_gpu_thread"),
    ("total", "render_targets_created"),
    ("last", "render_targets_live"),
)

EXIT_USAGE = 1
EXIT_REFUSED = 2


class UsageError(Exception):
    """A usage or parse error, exit code 1."""


class Refusal(Exception):
    """Runs that must not be compared, exit code 2."""


@dataclass
class Row:
    mean_ns: float
    outlier_variance: float | None


@dataclass
class Run:
    path: str
    columns: frozenset[str]
    host: dict[str, str]
    rows: dict[tuple[str, str], Row]

    @property
    def name(self) -> str:
        return os.path.basename(self.path)


@dataclass
class Discard:
    side: str
    run: str
    test_case: str
    benchmark: str
    reason: str


@dataclass
class Result:
    test_case: str
    benchmark: str
    values_a: list[float]
    values_b: list[float]
    verdict: str
    u: float | None = None
    p: float | None = None

    @property
    def ratio(self) -> float | None:
        return median_ratio(self.values_a, self.values_b)


@dataclass
class Comparison:
    runs_a: int
    runs_b: int
    identity: dict[str, str]
    varied: dict[str, tuple[list[str], list[str]]]
    warnings: list[str] = field(default_factory=list)
    results: dict[tuple[str, str], Result] = field(default_factory=dict)
    discards: list[Discard] = field(default_factory=list)
    missing: list[str] = field(default_factory=list)


def median_ratio(values_a: list[float], values_b: list[float]) -> float | None:
    """Returns median(B) / median(A), or None without values or when median(A) is 0."""
    if not values_a or not values_b:
        return None
    median_a = statistics.median(values_a)
    if median_a == 0:
        return None
    return statistics.median(values_b) / median_a


def expand_paths(patterns: list[str]) -> list[str]:
    """Expands globs here, since PowerShell passes them on as they are."""
    paths: list[str] = []
    for pattern in patterns:
        if any(character in pattern for character in "*?["):
            found = sorted(glob.glob(pattern))
            if not found:
                raise UsageError(f"no file matches {pattern}")
        elif os.path.isfile(pattern):
            found = [pattern]
        else:
            raise UsageError(f"no file {pattern}")
        for path in found:
            if path not in paths:
                paths.append(path)
    return paths


def parse_float(text: str, path: str, what: str) -> float:
    try:
        value = float(text)
    except ValueError:
        raise UsageError(f"{path}: {what} is not a number: '{text}'") from None
    if math.isnan(value):
        raise UsageError(f"{path}: {what} is not a number: '{text}'")
    return value


def load_rextest_run(path: str) -> Run:
    try:
        with open(path, newline="", encoding="utf-8") as file:
            reader = csv.DictReader(file)
            header = reader.fieldnames or []
            records = list(reader)
    except (OSError, UnicodeDecodeError, csv.Error) as error:
        raise UsageError(f"{path}: {error}") from None
    columns = frozenset(header)
    for required in ("test_case", "benchmark", "mean_ns"):
        if required not in columns:
            raise UsageError(f"{path}: no {required} column, not a rextest benchmark CSV")
    if not records:
        raise UsageError(f"{path}: no benchmark rows")

    host_columns = sorted(columns - BENCHMARK_COLUMNS)
    host = {column: records[0][column] or "" for column in host_columns}
    rows: dict[tuple[str, str], Row] = {}
    for record in records:
        for column in host_columns:
            if (record[column] or "") != host[column]:
                raise UsageError(
                    f"{path}: the {column} column differs between rows; one file holds one run"
                )
        key = (record["test_case"], record["benchmark"])
        if key in rows:
            raise UsageError(f"{path}: '{key[1]}' of '{key[0]}' appears twice")
        what = f"mean_ns of '{key[1]}'"
        variance_text = record.get("outlier_variance") or ""
        variance = None
        if variance_text:
            variance = parse_float(variance_text, path, f"outlier_variance of '{key[1]}'")
        rows[key] = Row(parse_float(record["mean_ns"], path, what), variance)
    return Run(path, columns, host, rows)


def mann_whitney_u(a: list[float], b: list[float]) -> tuple[float, float]:
    """Returns U of b against a, ties counted 0.5, and the exact two-sided p.

    U is 0 when every b is below every a. p counts every split of the pooled values into groups of
    the two sizes, through the distribution of rank sums.
    """
    n_a, n_b = len(a), len(b)
    if n_a == 0 or n_b == 0:
        raise ValueError("both samples need a value")
    pooled = sorted(a + b)
    # Midranks, doubled so they stay integers
    doubled_rank: dict[float, int] = {}
    index = 0
    while index < len(pooled):
        end = index
        while end + 1 < len(pooled) and pooled[end + 1] == pooled[index]:
            end += 1
        doubled_rank[pooled[index]] = (index + 1) + (end + 1)
        index = end + 1

    def u_of(doubled_rank_sum: int) -> float:
        return (doubled_rank_sum - n_b * (n_b + 1)) / 2

    observed = u_of(sum(doubled_rank[value] for value in b))
    center = n_a * n_b / 2
    sums: list[dict[int, int]] = [defaultdict(int) for _ in range(n_b + 1)]
    sums[0][0] = 1
    for value in a + b:
        rank = doubled_rank[value]
        for size in range(n_b, 0, -1):
            for total, count in list(sums[size - 1].items()):
                sums[size][total + rank] += count
    splits = math.comb(n_a + n_b, n_b)
    extreme = sum(
        count
        for total, count in sums[n_b].items()
        if abs(u_of(total) - center) >= abs(observed - center) - 1e-9
    )
    return observed, extreme / splits


def verdict(values_a: list[float], values_b: list[float], u: float, ratio: float | None) -> str:
    if len(values_a) < MIN_RUNS or len(values_b) < MIN_RUNS:
        return f"rerun ({len(values_a)} vs {len(values_b)})"
    if ratio is None:
        return "no regression" if u < len(values_a) * len(values_b) else "slower"
    if u == 0 and ratio <= FASTER_RATIO:
        return "faster"
    if ratio <= SLOWER_RATIO and u < len(values_a) * len(values_b):
        return "no regression"
    return "slower"


def is_baseline(benchmark: str) -> bool:
    return benchmark.startswith("baseline")


def check_one_build(side: str, runs: list[Run]) -> list[str]:
    common = frozenset.intersection(*(run.columns for run in runs))
    problems = []
    for column in BUILD_COLUMNS:
        values = sorted({run.host[column] for run in runs}) if column in common else []
        if len(values) > 1:
            problems.append(f"{column} of {side}: {values}")
    return problems


def check_identity(
    runs_a: list[Run], runs_b: list[Run], vary: list[str]
) -> tuple[dict[str, str], dict[str, tuple[list[str], list[str]]], list[str]]:
    mixed = check_one_build("A", runs_a) + check_one_build("B", runs_b)
    if mixed:
        raise Refusal(
            "a side holds runs of more than one build, give each side the runs of one commit:\n  "
            + "\n  ".join(mixed)
        )
    runs = runs_a + runs_b
    common = frozenset.intersection(*(run.columns for run in runs))
    identity: dict[str, str] = {}
    varied: dict[str, tuple[list[str], list[str]]] = {}
    warnings: list[str] = []
    problems: list[str] = []
    for column in IDENTITY_COLUMNS + WARN_COLUMNS:
        if column not in common:
            continue
        side_a = sorted({run.host[column] for run in runs_a})
        side_b = sorted({run.host[column] for run in runs_b})
        values = sorted(set(side_a) | set(side_b))
        if column in vary:
            varied[column] = (side_a, side_b)
        elif len(values) == 1:
            identity[column] = values[0]
        elif column in WARN_COLUMNS:
            warnings.append(f"{column} differs: A {side_a}, B {side_b}")
        else:
            problems.append(f"{column} differs: A {side_a}, B {side_b}")
    if problems:
        raise Refusal(
            "the runs were not taken on the same setup, use --vary COLUMN to allow one:\n  "
            + "\n  ".join(problems)
        )
    return identity, varied, warnings


def compare_rextest(
    runs_a: list[Run], runs_b: list[Run], vary: list[str], text_filter: str | None = None
) -> Comparison:
    identity, varied, warnings = check_identity(runs_a, runs_b, vary)
    comparison = Comparison(len(runs_a), len(runs_b), identity, varied, warnings)
    sides = [("A", run) for run in runs_a] + [("B", run) for run in runs_b]

    # A run whose baseline moved more than 10% from the median of every run is left out for that
    # test case
    baselines: dict[str, list[tuple[str, Run, float]]] = defaultdict(list)
    for side, run in sides:
        seen: set[str] = set()
        for (test_case, benchmark), row in run.rows.items():
            if is_baseline(benchmark) and test_case not in seen:
                seen.add(test_case)
                baselines[test_case].append((side, run, row.mean_ns))
    moved: dict[tuple[int, str], str] = {}
    for test_case, entries in baselines.items():
        median = statistics.median(value for _, _, value in entries)
        if median <= 0:
            continue
        for side, run, value in entries:
            change = (value - median) / median
            if abs(change) > BASELINE_TOLERANCE:
                reason = f"discard (baseline moved {change * 100:+.0f}%)"
                moved[(id(run), test_case)] = reason
                comparison.discards.append(Discard(side, run.name, test_case, "", reason))

    keys: list[tuple[str, str]] = []
    for _, run in sides:
        for key in run.rows:
            if key not in keys:
                keys.append(key)
    for test_case, benchmark in keys:
        if text_filter and text_filter not in test_case and text_filter not in benchmark:
            continue
        values: dict[str, list[float]] = {"A": [], "B": []}
        absent: dict[str, int] = {"A": 0, "B": 0}
        for side, run in sides:
            row = run.rows.get((test_case, benchmark))
            if row is None:
                absent[side] += 1
                continue
            if (id(run), test_case) in moved:
                continue
            # A baseline gets no verdict, and the moved baseline rule above judges it
            if (
                not is_baseline(benchmark)
                and row.outlier_variance is not None
                and row.outlier_variance > MAX_OUTLIER_VARIANCE
            ):
                comparison.discards.append(
                    Discard(side, run.name, test_case, benchmark, "discard (outlier variance)")
                )
                continue
            values[side].append(row.mean_ns)
        for side, count in absent.items():
            if count:
                comparison.missing.append(
                    f"'{benchmark}' of '{test_case}' is missing from {count} run(s) of {side}"
                )
        result = Result(test_case, benchmark, values["A"], values["B"], "baseline")
        if values["A"] and values["B"]:
            result.u, result.p = mann_whitney_u(values["A"], values["B"])
        if not is_baseline(benchmark):
            if result.u is None:
                result.verdict = f"rerun ({len(values['A'])} vs {len(values['B'])})"
            else:
                result.verdict = verdict(values["A"], values["B"], result.u, result.ratio)
        comparison.results[(test_case, benchmark)] = result
    return comparison


def format_ns(value: float) -> str:
    if value >= 100:
        return f"{value:.1f}"
    if value >= 1:
        return f"{value:.3f}"
    return f"{value:.4f}"


def median_and_mad(values: list[float]) -> tuple[str, str]:
    if not values:
        return "-", "-"
    median = statistics.median(values)
    mad = statistics.median(abs(value - median) for value in values)
    return format_ns(median), format_ns(mad)


def format_comparison(comparison: Comparison) -> str:
    lines = [f"rextest comparison: A {comparison.runs_a} runs, B {comparison.runs_b} runs"]
    for column, value in comparison.identity.items():
        lines.append(f"  {column}: {value}")
    for column, (side_a, side_b) in comparison.varied.items():
        lines.append(f"  varies {column}: A {', '.join(side_a)} / B {', '.join(side_b)}")
    for warning in comparison.warnings:
        lines.append(f"warning: {warning}")
    for missing in comparison.missing:
        lines.append(f"warning: {missing}")
    lines.append("")

    header = (
        "benchmark",
        "n_A",
        "n_B",
        "median_A",
        "mad_A",
        "median_B",
        "mad_B",
        "ratio",
        "U",
        "p",
        "verdict",
    )
    table: list[tuple[str, ...] | str] = []
    current_case = None
    for (test_case, benchmark), result in comparison.results.items():
        if test_case != current_case:
            current_case = test_case
            table.append(f"[{test_case}]")
        median_a, mad_a = median_and_mad(result.values_a)
        median_b, mad_b = median_and_mad(result.values_b)
        ratio = result.ratio
        table.append(
            (
                benchmark,
                str(len(result.values_a)),
                str(len(result.values_b)),
                median_a,
                mad_a,
                median_b,
                mad_b,
                "n/a" if ratio is None else f"{ratio:.3f}",
                "-" if result.u is None else f"{result.u:g}",
                "-" if result.p is None else f"{result.p:.4f}",
                result.verdict,
            )
        )
    cells = [header] + [row for row in table if isinstance(row, tuple)]
    widths = [max(len(row[index]) for row in cells) for index in range(len(header) - 1)]

    def line(row: tuple[str, ...]) -> str:
        parts = [row[0].ljust(widths[0])]
        parts += [cell.rjust(width) for cell, width in zip(row[1:-1], widths[1:])]
        return "  ".join(parts + [row[-1]]).rstrip()

    lines.append(line(header))
    for row in table:
        lines.append(row if isinstance(row, str) else line(row))

    if comparison.discards:
        lines.append("")
        lines.append("rerun:")
        for discard in comparison.discards:
            what = f"'{discard.benchmark}' of " if discard.benchmark else "every row of "
            lines.append(
                f"  {discard.side} {discard.run}: {what}'{discard.test_case}', {discard.reason}"
            )
    return "\n".join(lines)


def run_rextest(args: argparse.Namespace) -> int:
    paths_a = expand_paths(args.a)
    paths_b = expand_paths(args.b)
    for side, paths in (("A", paths_a), ("B", paths_b)):
        if len(paths) > MAX_RUNS:
            raise UsageError(f"{side} has {len(paths)} runs, the exact test takes at most {MAX_RUNS}")
    shared = set(paths_a) & set(paths_b)
    if shared:
        raise UsageError(f"a file is in both A and B: {sorted(shared)[0]}")
    for column in args.vary:
        if column not in IDENTITY_COLUMNS + WARN_COLUMNS:
            raise UsageError(
                f"--vary takes one of {', '.join(IDENTITY_COLUMNS + WARN_COLUMNS)}, not {column}"
            )
    runs_a = [load_rextest_run(path) for path in paths_a]
    runs_b = [load_rextest_run(path) for path in paths_b]
    comparison = compare_rextest(runs_a, runs_b, args.vary, args.filter)
    print(format_comparison(comparison))
    return 0


@dataclass
class CountersRun:
    path: str
    columns: list[str]
    values: dict[str, list[float]]
    info: dict[str, str] | None
    # Why a run info file could not be read under --no-info
    info_error: str = ""


@dataclass
class Window:
    first: int
    end: int
    seconds: float
    extended: bool = False

    @property
    def frames(self) -> int:
        return self.end - self.first


@dataclass
class CountersOptions:
    window: tuple[float, float] = (10.0, 40.0)
    min_frames: int = 300
    min_fps: float = 15.0
    vary: list[str] = field(default_factory=list)
    workload: list[str] = field(default_factory=list)
    targets: list[str] = field(default_factory=list)
    check_info: bool = True
    metrics: list[tuple[str, str]] = field(default_factory=list)


@dataclass
class RunResult:
    side: str
    run: CountersRun
    window: Window | None
    reason: str = ""
    metrics: dict[str, float] = field(default_factory=dict)


@dataclass
class Metric:
    name: str
    values_a: list[float]
    values_b: list[float]
    verdict: str = ""
    u: float | None = None
    p: float | None = None

    @property
    def ratio(self) -> float | None:
        return median_ratio(self.values_a, self.values_b)


@dataclass
class CountersComparison:
    options: CountersOptions
    runs: list[RunResult]
    identity: dict[str, str]
    varied: dict[str, tuple[list[str], list[str]]]
    warnings: list[str] = field(default_factory=list)
    metrics: dict[str, Metric] = field(default_factory=dict)
    verdict: str = ""
    u: float | None = None
    p: float | None = None

    def kept(self, side: str) -> int:
        return sum(1 for result in self.runs if result.side == side and result.window)


def load_run_info(path: str) -> dict[str, str]:
    try:
        with open(path, newline="", encoding="utf-8") as file:
            records = [record for record in csv.reader(file) if record]
    except (OSError, UnicodeDecodeError, csv.Error) as error:
        raise UsageError(f"{path}: {error}") from None
    if not records or records[0] != ["key", "value"]:
        raise UsageError(f"{path}: no key,value header, not a run info file")
    info: dict[str, str] = {}
    for line, record in enumerate(records[1:], start=2):
        if len(record) != 2:
            raise UsageError(f"{path}: line {line} has {len(record)} fields, not 2")
        info[record[0]] = record[1]
    return info


def load_counters_run(path: str, need_info: bool) -> CountersRun:
    try:
        with open(path, newline="", encoding="utf-8") as file:
            records = [record for record in csv.reader(file) if record]
    except (OSError, UnicodeDecodeError, csv.Error) as error:
        raise UsageError(f"{path}: {error}") from None
    header = records[0] if records else []
    if not header or header[0] != FRAME_INDEX or FRAME_TIME not in header:
        raise UsageError(f"{path}: no {FRAME_INDEX} and {FRAME_TIME} columns, not a counters CSV")
    if len(set(header)) != len(header):
        raise UsageError(f"{path}: a column appears twice")
    if len(records) < 2:
        raise UsageError(f"{path}: no frame rows")
    columns = header[1:]
    values: dict[str, list[float]] = {column: [] for column in columns}
    for line, record in enumerate(records[1:], start=2):
        if len(record) != len(header):
            raise UsageError(
                f"{path}: line {line} has {len(record)} fields, the header has {len(header)}"
            )
        for column, text in zip(columns, record[1:]):
            values[column].append(parse_float(text, path, f"{column} on line {line}"))
    if min(values[FRAME_TIME]) < 0:
        raise UsageError(f"{path}: a negative {FRAME_TIME}")
    info_path = path + ".info"
    info = None
    info_error = ""
    if os.path.isfile(info_path):
        try:
            info = load_run_info(info_path)
        except UsageError as error:
            if need_info:
                raise
            info_error = str(error)
    elif need_info:
        raise Refusal(
            f"{path} has no run info file {os.path.basename(info_path)}; give --no-info to compare"
            " without checking the setup"
        )
    return CountersRun(path, columns, values, info, info_error)


def select_window(
    frame_times: list[float], start: float, end: float, min_frames: int, min_fps: float
) -> Window | str:
    """Returns the rows whose cumulative frame time is in [start, end) seconds, or why none are.

    A slow run gets min_frames rows from start instead, past end.
    """
    cumulative = list(itertools.accumulate(frame_times))
    first = bisect.bisect_left(cumulative, start * 1e6)
    last = bisect.bisect_left(cumulative, end * 1e6)
    extended = False
    if last - first < min_frames and (last - first) / (end - start) < min_fps:
        available = len(cumulative) - first
        if available < min_frames:
            return f"too short ({available} frames from {start:g} s, {min_frames} needed)"
        last = first + min_frames
        extended = True
    elif last == len(cumulative):
        return f"too short (ends at {cumulative[-1] / 1e6:.1f} s, before {end:g} s)"
    if last == first:
        return "too short (no frame in the window)"
    before = cumulative[first - 1] if first else 0.0
    return Window(first, last, (cumulative[last - 1] - before) / 1e6, extended)


def percentile(values: list[float], percent: float) -> float:
    """Nearest rank percentile."""
    ordered = sorted(values)
    rank = max(1, math.ceil(percent / 100 * len(ordered)))
    return ordered[rank - 1]


def split_build(path: str, stamp: str) -> tuple[str, str]:
    """Splits a build stamp into its version and its <platform>-<config> part."""
    parts = stamp[len(BUILD_PREFIX) :].split("@", 1)[0].rsplit("-", 3)
    if not stamp.startswith(BUILD_PREFIX) or len(parts) != 4:
        raise UsageError(f"{path}.info: build '{stamp}' is not a build stamp")
    return parts[0], "-".join(parts[1:])


def is_varied(key: str, vary: list[str]) -> bool:
    return key in vary or (key.startswith(SETTING_PREFIX) and key[len(SETTING_PREFIX) :] in vary)


def check_counters_identity(
    runs_a: list[CountersRun], runs_b: list[CountersRun], vary: list[str]
) -> tuple[dict[str, str], dict[str, tuple[list[str], list[str]]], list[str]]:
    mixed = []
    for side, runs in (("A", runs_a), ("B", runs_b)):
        versions = sorted({split_build(run.path, run.info.get(BUILD_KEY, ""))[0] for run in runs})
        if len(versions) > 1:
            mixed.append(f"build of {side}: {versions}")
    if mixed:
        raise Refusal(
            "a side holds runs of more than one build, give each side the runs of one build:\n  "
            + "\n  ".join(mixed)
        )

    def values_of(run: CountersRun) -> dict[str, str]:
        values = {
            key: value
            for key, value in run.info.items()
            if key not in COUNTERS_NEVER_COMPARED_KEYS and key != BUILD_KEY
        }
        values[BUILD_KEY] = split_build(run.path, run.info[BUILD_KEY])[1]
        return values

    values_a = [values_of(run) for run in runs_a]
    values_b = [values_of(run) for run in runs_b]
    keys = sorted({key for values in values_a + values_b for key in values})
    keys.sort(key=lambda key: (key.startswith(SETTING_PREFIX), key not in COUNTERS_IDENTITY_KEYS))
    keys.remove(BUILD_KEY)
    keys.insert(0, BUILD_KEY)
    identity: dict[str, str] = {}
    varied: dict[str, tuple[list[str], list[str]]] = {}
    warnings: list[str] = []
    problems: list[str] = []
    for key in keys:
        missing = DEFAULT_VALUE if key.startswith(SETTING_PREFIX) else ABSENT_VALUE
        side_a = sorted({values.get(key, missing) for values in values_a})
        side_b = sorted({values.get(key, missing) for values in values_b})
        values = sorted(set(side_a) | set(side_b))
        if key.startswith(SETTING_PREFIX) and REDACTED in values:
            continue
        if is_varied(key, vary):
            varied[key] = (side_a, side_b)
        elif len(values) == 1:
            identity[key] = values[0]
        elif key in COUNTERS_WARN_KEYS:
            warnings.append(f"{key} differs: A {side_a}, B {side_b}")
        else:
            problems.append(f"{key} differs: A {side_a}, B {side_b}")
    if problems:
        raise Refusal(
            "the runs were not taken on the same setup, use --vary KEY to allow one:\n  "
            + "\n  ".join(problems)
        )
    for name in vary:
        if not any(is_varied(key, [name]) for key in keys):
            warnings.append(f"--vary {name} matches no key of the run info")
    return identity, varied, warnings


def metric_value(
    run: CountersRun, window: Window, kind: str, counter: str, gauges: set[str]
) -> float:
    values = run.values[counter]
    if kind == "total":
        return sum(values)
    if kind == "last":
        return values[-1]
    if kind == "max" and counter in gauges:
        return max(values)
    windowed = values[window.first : window.end]
    if kind == "median":
        return statistics.median(windowed)
    if kind == "max":
        return max(windowed)
    return percentile(windowed, 95 if kind == "p95" else 99)


def run_metrics(
    run: CountersRun, window: Window, names: list[tuple[str, str]], gauges: set[str]
) -> dict[str, float]:
    metrics = {
        "window_frames": float(window.frames),
        "window_fps": window.frames / window.seconds if window.seconds > 0 else 0.0,
    }
    for kind, counter in names:
        metrics[f"{kind}:{counter}"] = metric_value(run, window, kind, counter, gauges)
    return metrics


def metric_verdict(metric: Metric) -> str:
    """The 5 vs 5 rule for one metric. Without a ratio, U alone decides."""
    n_a, n_b = len(metric.values_a), len(metric.values_b)
    if n_a < MIN_RUNS or n_b < MIN_RUNS or metric.u is None:
        return f"rerun ({n_a} vs {n_b})"
    ratio = metric.ratio
    if ratio is None:
        if metric.u == 0:
            return "faster"
        return "slower" if metric.u == n_a * n_b else "no regression"
    if metric.u == 0 and ratio <= FRAME_TIME_FASTER_RATIO:
        return "faster"
    if ratio <= FRAME_TIME_SLOWER_RATIO:
        return "no regression"
    return "slower"


def frame_time_verdict(median: Metric, p99: Metric, u: float | None) -> str:
    """The end-to-end rule of the phase 2 plan, on the per-run median and p99 frame times."""
    n_a, n_b = len(median.values_a), len(median.values_b)
    if n_a < MIN_RUNS or n_b < MIN_RUNS or u is None:
        return f"rerun ({n_a} vs {n_b})"
    ratio, p99_ratio = median.ratio, p99.ratio
    if ratio is None or p99_ratio is None:
        return "no verdict (a frame time of A is 0)"
    if u == 0 and ratio <= FRAME_TIME_FASTER_RATIO:
        return "faster"
    if ratio <= FRAME_TIME_SLOWER_RATIO and p99_ratio <= FRAME_TIME_P99_RATIO:
        return "no regression"
    return "slower"


def compare_counters(
    runs_a: list[CountersRun], runs_b: list[CountersRun], options: CountersOptions
) -> CountersComparison:
    if options.check_info:
        identity, varied, warnings = check_counters_identity(runs_a, runs_b, options.vary)
    else:
        identity, varied, warnings = {}, {}, ["the run info is not checked (--no-info)"]
    runs = runs_a + runs_b
    columns = [column for column in runs[0].columns if all(column in run.values for run in runs)]
    left_out = sorted({column for run in runs for column in run.columns} - set(columns))
    if left_out:
        warnings.append(f"counters not in every run are left out: {', '.join(left_out)}")
    counters = [column for column in columns if column != FRAME_TIME]

    gauges: set[str] = set()
    without_gauges = 0
    for run in runs:
        if run.info_error:
            warnings.append(f"the run info is not read, its gauges are unknown: {run.info_error}")
        if run.info is None or "gauges" not in run.info:
            without_gauges += 1
        else:
            gauges.update(name for name in run.info["gauges"].split(";") if name)
    if without_gauges:
        warnings.append(
            f"{without_gauges} run(s) name no gauges in their run info, so a counter no run names"
            " as a gauge counts as an accumulator"
        )

    names = [(kind, FRAME_TIME) for kind in ("median", "p95", "p99", "max")]
    names += [("median", counter) for counter in counters]
    names += [name for name in DEFAULT_RUN_METRICS if name[1] in counters]
    judged = list(options.metrics)
    for counter in options.targets:
        if counter not in counters:
            warnings.append(f"the target counter {counter} is not in every run")
        elif not any(name[1] == counter for name in judged):
            judged.append(("median", counter))
    for kind, counter in judged:
        if counter not in columns:
            raise UsageError(f"--metric {kind}:{counter}: {counter} is not in every run")
        if kind == "total" and counter in gauges:
            warnings.append(f"total:{counter} sums a gauge")
        if (kind, counter) not in names:
            names.append((kind, counter))

    comparison = CountersComparison(options, [], identity, varied, warnings)
    start, end = options.window
    for side, side_runs in (("A", runs_a), ("B", runs_b)):
        for run in side_runs:
            window = select_window(
                run.values[FRAME_TIME], start, end, options.min_frames, options.min_fps
            )
            if isinstance(window, str):
                comparison.runs.append(RunResult(side, run, None, window))
            else:
                metrics = run_metrics(run, window, names, gauges)
                comparison.runs.append(RunResult(side, run, window, "", metrics))

    metric_names = list(next((result.metrics for result in comparison.runs if result.window), {}))
    for name in metric_names:
        values: dict[str, list[float]] = {"A": [], "B": []}
        for result in comparison.runs:
            if result.window:
                values[result.side].append(result.metrics[name])
        comparison.metrics[name] = Metric(name, values["A"], values["B"])
    for kind, counter in judged:
        name = f"{kind}:{counter}"
        metric = comparison.metrics.setdefault(name, Metric(name, [], []))
        if metric.values_a and metric.values_b:
            metric.u, metric.p = mann_whitney_u(metric.values_a, metric.values_b)
        metric.verdict = metric_verdict(metric)

    workload = []
    for counter in WORKLOAD_COUNTERS + tuple(options.workload):
        if counter in options.targets or counter in workload:
            continue
        if counter not in counters:
            if counter in options.workload:
                warnings.append(f"the workload counter {counter} is not in every run")
            continue
        workload.append(counter)
    differing = []
    for counter in workload:
        metric = comparison.metrics.get(f"median:{counter}")
        if metric and metric.values_a and metric.values_b:
            median_a = statistics.median(metric.values_a)
            median_b = statistics.median(metric.values_b)
            if median_a != median_b:
                differing.append(
                    f"{counter} A {format_value(median_a)} / B {format_value(median_b)}"
                )
    if differing:
        warnings.append(
            "the workload differs, check that A and B ran the same scene: " + ", ".join(differing)
        )

    median = comparison.metrics.get(f"median:{FRAME_TIME}", Metric("", [], []))
    p99 = comparison.metrics.get(f"p99:{FRAME_TIME}", Metric("", [], []))
    if median.values_a and median.values_b:
        comparison.u, comparison.p = mann_whitney_u(median.values_a, median.values_b)
    comparison.verdict = frame_time_verdict(median, p99, comparison.u)
    return comparison


def format_value(value: float) -> str:
    if value == int(value) and abs(value) < 1e15:
        return str(int(value))
    if abs(value) >= 100:
        return f"{value:.1f}"
    return f"{value:.3f}"


def format_counters_comparison(comparison: CountersComparison) -> str:
    options = comparison.options
    start, end = options.window
    lines = [
        f"counters comparison: A {comparison.kept('A')} runs, B {comparison.kept('B')} runs kept,"
        f" window {start:g}-{end:g} s, or {options.min_frames} frames from {start:g} s below"
        f" {options.min_fps:g} fps"
    ]
    for key, value in comparison.identity.items():
        lines.append(f"  {key}: {value}")
    for key, (side_a, side_b) in comparison.varied.items():
        lines.append(f"  varies {key}: A {', '.join(side_a)} / B {', '.join(side_b)}")
    for warning in comparison.warnings:
        lines.append(f"warning: {warning}")
    lines.append("")
    lines.append("runs:")
    for result in comparison.runs:
        if result.window:
            window = result.window
            fps = result.metrics["window_fps"]
            text = f"{window.frames} frames in {window.seconds:.1f} s, {fps:.1f} fps"
            if window.extended:
                text += f", extended to {options.min_frames} frames"
        else:
            text = f"left out, {result.reason}"
        lines.append(f"  {result.side} {result.run.path}: {text}")
    lines.append("")

    header = ("metric", "median_A", "mad_A", "median_B", "mad_B", "ratio", "U", "p", "verdict")
    table = [header]
    for name, metric in comparison.metrics.items():
        cells = [name]
        for values in (metric.values_a, metric.values_b):
            if values:
                median = statistics.median(values)
                mad = statistics.median(abs(value - median) for value in values)
                cells += [format_value(median), format_value(mad)]
            else:
                cells += ["-", "-"]
        ratio = metric.ratio
        cells.append("n/a" if ratio is None else f"{ratio:.3f}")
        if metric.verdict:
            cells.append("-" if metric.u is None else f"{metric.u:g}")
            cells.append("-" if metric.p is None else f"{metric.p:.4f}")
        else:
            cells += ["", ""]
        cells.append(metric.verdict)
        table.append(tuple(cells))
    widths = [max(len(row[index]) for row in table) for index in range(len(header) - 1)]
    for row in table:
        parts = [row[0].ljust(widths[0])] + [
            cell.rjust(width) for cell, width in zip(row[1:-1], widths[1:])
        ]
        lines.append("  ".join(parts + [row[-1]]).rstrip())
    lines.append("")

    median = comparison.metrics.get(f"median:{FRAME_TIME}")
    p99 = comparison.metrics.get(f"p99:{FRAME_TIME}")
    details = []
    if not comparison.verdict.startswith("rerun"):
        details.append(f"{comparison.kept('A')} vs {comparison.kept('B')} runs")
    if median and median.ratio is not None:
        details.append(f"median frame time ratio {median.ratio:.3f}")
    if p99 and p99.ratio is not None:
        details.append(f"p99 ratio {p99.ratio:.3f}")
    if comparison.u is not None:
        details.append(f"U {comparison.u:g}, p {comparison.p:.4f}")
    suffix = f" ({', '.join(details)})" if details else ""
    lines.append(f"verdict: {comparison.verdict}{suffix}")
    return "\n".join(lines)


def parse_window(text: str) -> tuple[float, float]:
    parts = text.split(":")
    try:
        start, end = (float(part) for part in parts) if len(parts) == 2 else (math.nan, math.nan)
    except ValueError:
        start = end = math.nan
    if not (math.isfinite(start) and math.isfinite(end) and 0 <= start < end):
        raise UsageError(f"--window takes START:END in seconds with START below END, not {text}")
    return start, end


def parse_metric(text: str) -> tuple[str, str]:
    kind, _, counter = text.partition(":")
    if kind not in METRIC_KINDS or not counter:
        raise UsageError(f"--metric takes KIND:COUNTER with KIND one of {', '.join(METRIC_KINDS)}")
    return kind, counter


def run_counters(args: argparse.Namespace) -> int:
    options = CountersOptions(
        parse_window(args.window),
        args.min_frames,
        args.min_fps,
        args.vary,
        args.workload,
        args.target,
        not args.no_info,
        [parse_metric(text) for text in args.metric],
    )
    if options.min_frames < 1:
        raise UsageError("--min-frames takes 1 or more")
    if not (options.min_fps >= 0):
        raise UsageError("--min-fps takes 0 or more")
    paths_a = expand_paths(args.a)
    paths_b = expand_paths(args.b)
    for side, paths in (("A", paths_a), ("B", paths_b)):
        if len(paths) > MAX_RUNS:
            raise UsageError(
                f"{side} has {len(paths)} runs, the exact test takes at most {MAX_RUNS}"
            )
    shared = set(paths_a) & set(paths_b)
    if shared:
        raise UsageError(f"a file is in both A and B: {sorted(shared)[0]}")
    runs_a = [load_counters_run(path, options.check_info) for path in paths_a]
    runs_b = [load_counters_run(path, options.check_info) for path in paths_b]
    comparison = compare_counters(runs_a, runs_b, options)
    print(format_counters_comparison(comparison))
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    rextest = modes.add_parser("rextest", help="compare rextest benchmark CSV files")
    rextest.add_argument("--a", nargs="+", required=True, help="CSV files or globs of build A")
    rextest.add_argument("--b", nargs="+", required=True, help="CSV files or globs of build B")
    rextest.add_argument(
        "--vary",
        action="append",
        default=[],
        metavar="COLUMN",
        help="an identity column allowed to differ, for example compiler",
    )
    rextest.add_argument("--filter", help="only benchmarks whose test case or name holds this text")
    rextest.set_defaults(run=run_rextest)

    counters = modes.add_parser("counters", help="compare counters CSV files")
    counters.add_argument("--a", nargs="+", required=True, help="CSV files or globs of build A")
    counters.add_argument("--b", nargs="+", required=True, help="CSV files or globs of build B")
    counters.add_argument(
        "--window",
        default="10:40",
        metavar="START:END",
        help="seconds of cumulative frame time to compare, 10:40 by default",
    )
    counters.add_argument(
        "--min-frames",
        type=int,
        default=300,
        help="frames a slow run's window is extended to, 300 by default",
    )
    counters.add_argument(
        "--min-fps",
        type=float,
        default=15.0,
        help="fps below which a window is extended to --min-frames, 15 by default",
    )
    counters.add_argument(
        "--vary",
        action="append",
        default=[],
        metavar="KEY",
        help="a run info key or setting name allowed to differ, for example perf.gpu_timing",
    )
    counters.add_argument(
        "--workload",
        action="append",
        default=[],
        metavar="COUNTER",
        help="a counter that must be equal for A and B, beside draw_calls and vertices_processed",
    )
    counters.add_argument(
        "--target",
        action="append",
        default=[],
        metavar="COUNTER",
        help="a counter the change alters by design: it gets a verdict on its median unless"
        " --metric names it, and is left out of the workload check",
    )
    counters.add_argument(
        "--metric",
        action="append",
        default=[],
        metavar="KIND:COUNTER",
        help="a verdict for one figure of each run, KIND one of " + ", ".join(METRIC_KINDS),
    )
    counters.add_argument(
        "--no-info", action="store_true", help="compare runs without their run info files"
    )
    counters.set_defaults(run=run_counters)
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    try:
        args = parser.parse_args(argv)
    except SystemExit as error:
        return EXIT_USAGE if error.code else 0
    try:
        return args.run(args)
    except UsageError as error:
        print(f"error: {error}", file=sys.stderr)
        return EXIT_USAGE
    except Refusal as error:
        print(f"refused: {error}", file=sys.stderr)
        return EXIT_REFUSED


if __name__ == "__main__":
    sys.exit(main())
