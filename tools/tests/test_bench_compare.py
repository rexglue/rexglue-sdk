import csv
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))

from bench_compare import compare_rextest, load_rextest_run, main, mann_whitney_u

SCHEMA1_COLUMNS = (
    "schema,test_case,benchmark,samples,iterations,mean_ns,mean_low_ns,mean_high_ns,std_dev_ns,"
    "config,commit,sdk_version,compiler,os,os_version,arch,cpu,logical_cores,memory_mb,run_utc"
).split(",")
SCHEMA2_COLUMNS = (
    "schema,test_case,benchmark,samples,iterations,mean_ns,mean_low_ns,mean_high_ns,std_dev_ns,"
    "outlier_variance,outliers_low_severe,outliers_high_severe,config,commit,commit_dirty,"
    "sdk_version,compiler,os,os_version,os_build,arch,arch_norm,cpu,logical_cores,memory_mb,"
    "priority,power_source,power_profile,cpu_governor,run_utc"
).split(",")
HOST = {
    "config": "Release",
    "commit": "0123abc",
    "commit_dirty": "0",
    "sdk_version": "0.13.0-dev.0123abc",
    "compiler": "Clang 20.1.8",
    "os": "Windows",
    "os_version": " Professional",
    "os_build": "26300",
    "arch": "AMD64",
    "arch_norm": "x86_64",
    "cpu": "Fixture CPU, 8 cores",
    "logical_cores": "8",
    "memory_mb": "16384",
    "priority": "high",
    "power_source": "ac",
    "power_profile": "scheme:balanced overlay:none",
    "cpu_governor": "n/a",
    "run_utc": "2026-01-02T03:04:05Z",
}
CASE = "Shared memory requests"


def write_run(path, benchmarks, schema=2, **host):
    """Writes one run. benchmarks maps a name to a mean, or to a (mean, outlier variance) pair."""
    columns = SCHEMA2_COLUMNS if schema == 2 else SCHEMA1_COLUMNS
    values = dict(HOST, **host)
    with open(path, "w", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=columns, extrasaction="ignore")
        writer.writeheader()
        for name, value in benchmarks.items():
            mean, variance = value if isinstance(value, tuple) else (value, 0.04)
            row = dict(values, schema=str(schema), test_case=CASE, benchmark=name)
            row.update(samples="100", iterations="1000", mean_ns=str(mean))
            row.update(mean_low_ns=str(mean), mean_high_ns=str(mean), std_dev_ns="0.1")
            row.update(outlier_variance=str(variance), outliers_low_severe="0")
            row.update(outliers_high_severe="0")
            writer.writerow(row)
    return str(path)


def write_side(folder, side, means, schema=2, **host):
    """Writes one run per mean of the benchmark 'work', each with a baseline of 1 ns."""
    folder.mkdir(exist_ok=True)
    paths = []
    for index, mean in enumerate(means):
        path = folder / f"{side}-{index}.csv"
        paths.append(write_run(path, {"baseline: an empty call": 1.0, "work": mean}, schema, **host))
    return paths


def compare_paths(paths_a, paths_b, vary=()):
    runs_a = [load_rextest_run(path) for path in paths_a]
    runs_b = [load_rextest_run(path) for path in paths_b]
    return compare_rextest(runs_a, runs_b, list(vary))


def test_mann_whitney_u_is_zero_when_every_b_is_below_every_a():
    u, p = mann_whitney_u([10, 11, 12, 13, 14], [1, 2, 3, 4, 5])
    assert u == 0
    assert abs(p - 2 / 252) < 1e-12


def test_mann_whitney_counts_ties_as_half():
    # b = 2 beats a = 1 and ties a = 2, and b = 3 beats both
    u, _ = mann_whitney_u([1, 2], [2, 3])
    assert u == 3.5
    u, p = mann_whitney_u([5, 5, 5], [5, 5, 5])
    assert u == 4.5
    assert p == 1.0


def test_mann_whitney_p_with_partial_ties():
    # Midranks 1, 3, 3, 3, 5.5, 5.5. 6 of the 20 splits give U >= 8 or U <= 1.
    u, p = mann_whitney_u([1, 2, 2], [2, 3, 3])
    assert u == 8
    assert abs(p - 6 / 20) < 1e-12


def test_more_than_twelve_runs_is_a_usage_error(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 13)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 1
    assert "A has 13 runs" in capsys.readouterr().err


def test_vary_with_a_column_outside_the_identity_set_is_a_usage_error(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b, "--vary", "commit"]) == 1
    assert "--vary takes one of" in capsys.readouterr().err


def test_a_file_whose_rows_hold_two_runs_is_a_usage_error(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    with open(paths_a[0], newline="", encoding="utf-8") as file:
        rows = list(csv.DictReader(file))
    rows[1]["run_utc"] = "2026-02-03T04:05:06Z"
    with open(paths_a[0], "w", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=SCHEMA2_COLUMNS)
        writer.writeheader()
        writer.writerows(rows)
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 1
    assert "the run_utc column differs between rows" in capsys.readouterr().err


def test_a_file_in_both_sides_is_a_usage_error(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 4) + paths_a[:1]
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 1
    assert "a file is in both A and B" in capsys.readouterr().err


def test_schema1_and_schema2_files_pair_on_common_columns(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10, 10, 10, 10, 10], schema=1)
    paths_b = write_side(tmp_path, "b", [10, 10, 10, 10, 10], schema=2, os_build="99999")
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0
    output = capsys.readouterr().out
    assert "os_build" not in output
    comparison = compare_paths(paths_a, paths_b)
    assert comparison.results[(CASE, "work")].verdict == "no regression"


def test_runs_that_differ_only_in_commit_sdk_version_and_run_utc_pair(tmp_path):
    paths_a = write_side(tmp_path, "a", [10] * 5, commit="aaaaaaa", sdk_version="0.13.0-dev.aaaaaaa")
    paths_b = write_side(
        tmp_path,
        "b",
        [10] * 5,
        commit="bbbbbbb",
        commit_dirty="1",
        sdk_version="0.13.0-dev.bbbbbbb",
        run_utc="2026-02-03T04:05:06Z",
    )
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0


def test_a_side_with_runs_of_two_commits_is_refused(tmp_path, capsys):
    paths_a = write_side(tmp_path / "a1", "a", [10] * 2)
    paths_a += write_side(tmp_path / "a2", "a", [10] * 3, commit="ccccccc")
    paths_b = write_side(tmp_path / "b", "b", [10] * 5, commit="bbbbbbb")
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 2
    assert "commit of A: ['0123abc', 'ccccccc']" in capsys.readouterr().err
    paths_b = write_side(tmp_path / "b2", "b", [10] * 4, commit="bbbbbbb")
    paths_b += write_side(tmp_path / "b3", "b", [10], commit="bbbbbbb", commit_dirty="1")
    assert main(["rextest", "--a", *paths_a[:2], "--b", *paths_b]) == 2
    assert "commit_dirty of B: ['0', '1']" in capsys.readouterr().err


def test_a_compiler_difference_is_refused(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 5, compiler="MSVC 19.44")
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 2
    assert "compiler differs" in capsys.readouterr().err


def test_vary_allows_a_compiler_difference(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 5, compiler="MSVC 19.44")
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b, "--vary", "compiler"]) == 0
    output = capsys.readouterr().out
    assert "varies compiler: A Clang 20.1.8 / B MSVC 19.44" in output


def test_a_power_profile_difference_only_warns(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 5)
    paths_b = write_side(tmp_path, "b", [10] * 5, power_profile="scheme:balanced overlay:other")
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0
    assert "warning: power_profile differs" in capsys.readouterr().out


def test_a_moved_baseline_discards_the_run_for_its_test_case(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 6)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    write_run(paths_a[0], {"baseline: an empty call": 1.2, "work": 50.0})
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0
    output = capsys.readouterr().out
    assert "a-0.csv: every row of 'Shared memory requests', discard (baseline moved +20%)" in output
    result = compare_paths(paths_a, paths_b).results[(CASE, "work")]
    assert len(result.values_a) == 5
    assert result.verdict == "no regression"


def test_outlier_variance_above_half_discards_the_row(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 6)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    write_run(paths_a[0], {"baseline: an empty call": 1.0, "work": (50.0, 0.6)})
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0
    assert "a-0.csv: 'work' of 'Shared memory requests', discard (outlier variance)" in (
        capsys.readouterr().out
    )
    result = compare_paths(paths_a, paths_b).results[(CASE, "work")]
    assert len(result.values_a) == 5
    assert result.verdict == "no regression"
    # An empty call often has a high outlier variance, and its row stays
    write_run(paths_a[0], {"baseline: an empty call": (1.0, 0.8), "work": 10.0})
    comparison = compare_paths(paths_a, paths_b)
    assert not comparison.discards
    assert len(comparison.results[(CASE, "baseline: an empty call")].values_a) == 6


def test_verdicts_faster_no_regression_and_slower(tmp_path):
    a = [100, 101, 102, 103, 104]
    cases = {
        "faster": [90, 91, 92, 93, 94],
        "no regression": [101, 102, 103, 104, 105],
        "slower": [110, 111, 112, 113, 114],
    }
    for expected, b in cases.items():
        folder = tmp_path / expected.replace(" ", "_")
        comparison = compare_paths(write_side(folder, "a", a), write_side(folder, "b", b))
        assert comparison.results[(CASE, "work")].verdict == expected
        assert comparison.results[(CASE, "baseline: an empty call")].verdict == "baseline"
    # 3% slower, but every B above every A
    folder = tmp_path / "every_b_above"
    comparison = compare_paths(
        write_side(folder, "a", a), write_side(folder, "b", [105, 105, 106, 106, 107])
    )
    assert comparison.results[(CASE, "work")].verdict == "slower"
    # 3% faster is not faster
    folder = tmp_path / "small_gain"
    comparison = compare_paths(
        write_side(folder, "a", a), write_side(folder, "b", [97, 97, 98, 98, 99])
    )
    assert comparison.results[(CASE, "work")].verdict == "no regression"


def test_fewer_than_five_kept_runs_asks_for_a_rerun(tmp_path, capsys):
    paths_a = write_side(tmp_path, "a", [10] * 4)
    paths_b = write_side(tmp_path, "b", [10] * 5)
    assert main(["rextest", "--a", *paths_a, "--b", *paths_b]) == 0
    assert "rerun (4 vs 5)" in capsys.readouterr().out


def test_globs_are_expanded_by_the_script(tmp_path, capsys):
    write_side(tmp_path / "a", "run", [10] * 5)
    write_side(tmp_path / "b", "run", [10] * 5)
    pattern_a = str(tmp_path / "a" / "run-*.csv")
    pattern_b = str(tmp_path / "b" / "*.csv")
    assert main(["rextest", "--a", pattern_a, "--b", pattern_b]) == 0
    assert "A 5 runs, B 5 runs" in capsys.readouterr().out
    assert main(["rextest", "--a", str(tmp_path / "none-*.csv"), "--b", pattern_b]) == 1
