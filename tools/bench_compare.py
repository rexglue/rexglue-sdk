#!/usr/bin/env python3
"""Compare benchmark runs of two builds.

rextest mode reads the CSV files of rextest_benchmark_all, one file per run, and gives a verdict for
each benchmark from the per-run means of build A and build B.
"""

from __future__ import annotations

import argparse
import csv
import glob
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
        if not self.values_a or not self.values_b:
            return None
        median_a = statistics.median(self.values_a)
        if median_a == 0:
            return None
        return statistics.median(self.values_b) / median_a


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
