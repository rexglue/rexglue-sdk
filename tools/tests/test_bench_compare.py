import csv
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "tools"))

from bench_compare import (
    CountersOptions,
    compare_counters,
    compare_rextest,
    load_counters_run,
    load_rextest_run,
    main,
    mann_whitney_u,
    select_window,
)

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


INFO = {
    "schema": "1",
    "build": "build: rexglue-v0.13.0.47-dev.g0123abc-win-amd64-RelWithDebInfo@20261206_0025",
    "start_utc": "2026-12-06T08:47:42Z",
    "gauges": "active_threads",
    "sdl_video_driver": "windows",
    "surface_px": "1280x720",
    "backend": "vulkan",
    "gpu": "Fixture GPU",
    "vendor_id": "0x1234",
    "device_id": "0x5678",
    "api_version": "1.4.329",
    "driver_version": "0x1",
    "driver_id": "4",
    "driver_name": "Fixture",
    "driver_info": "1.0",
    "render_path": "host_rt",
    "present_mode": "immediate",
    "setting.app.user_root": "<set>",
    "setting.gpu.vsync": "false",
    "setting.perf.counters_csv": "<set>",
}


def write_counters(folder, frame_times, counters=None, info=True, **changes):
    """Writes counters.csv and its .info into folder and returns the CSV path.

    counters maps a column to one value per row or to one value for every row. changes edit the
    info, and a value of None removes its key.
    """
    folder.mkdir(parents=True)
    columns = {"frame_time_us": frame_times, "draw_calls": 100, "vertices_processed": 3000}
    columns["active_threads"] = 7
    columns.update(counters or {})
    path = folder / "counters.csv"
    with open(path, "w", newline="", encoding="utf-8") as file:
        writer = csv.writer(file)
        writer.writerow(["frame_index", *columns])
        for index in range(len(frame_times)):
            row = [index]
            for value in columns.values():
                row.append(value[index] if isinstance(value, list) else value)
            writer.writerow(row)
    if info:
        values = dict(INFO, **changes)
        with open(f"{path}.info", "w", newline="", encoding="utf-8") as file:
            writer = csv.writer(file)
            writer.writerow(["key", "value"])
            writer.writerows((key, value) for key, value in values.items() if value is not None)
    return str(path)


def write_counters_side(folder, side, frame_times, seconds=5.0, **kwargs):
    """Writes one run per frame time, each that frame time for every frame of the given seconds."""
    paths = []
    for index, frame_time in enumerate(frame_times):
        count = int(seconds * 1e6 / frame_time)
        paths.append(write_counters(folder / f"{side}-{index}", [frame_time] * count, **kwargs))
    return paths


SHORT_WINDOW = ["--window", "1:4", "--min-frames", "100"]


def counters_main(paths_a, paths_b, *extra):
    return main(["counters", "--a", *paths_a, "--b", *paths_b, *SHORT_WINDOW, *extra])


def compare_counter_paths(paths_a, paths_b, **options):
    options.setdefault("window", (1.0, 4.0))
    options.setdefault("min_frames", 100)
    runs_a = [load_counters_run(path, True) for path in paths_a]
    runs_b = [load_counters_run(path, True) for path in paths_b]
    return compare_counters(runs_a, runs_b, CountersOptions(**options))


def test_window_selects_rows_by_cumulative_frame_time():
    # 10 s at 20 ms, then 10 ms frames; row 499 ends at 10 s
    frame_times = [20000] * 500 + [10000] * 4000
    window = select_window(frame_times, 10, 40, 300, 15)
    assert (window.first, window.end, window.extended) == (499, 3499, False)
    assert abs(window.seconds - 30.01) < 1e-9
    # Rows ending before the start are left out, whatever their index
    window = select_window([10000] * 4000, 10, 40, 300, 15)
    assert (window.first, window.end) == (999, 3999)


def test_window_extends_to_min_frames_for_slow_runs(tmp_path, capsys):
    # 8 fps: 240 rows in 10-40 s, so the window takes 300 rows from 10 s
    window = select_window([125000] * 400, 10, 40, 300, 15)
    assert (window.first, window.end, window.extended) == (79, 379, True)
    assert window.seconds == 37.5
    # 20 fps is above --min-fps, so 600 rows stay 600 rows
    window = select_window([50000] * 1000, 10, 40, 1000, 15)
    assert (window.first, window.end, window.extended) == (199, 799, False)
    paths_a = write_counters_side(tmp_path, "a", [125000] * 5, seconds=50)
    paths_b = write_counters_side(tmp_path, "b", [125000] * 5, seconds=50)
    assert main(["counters", "--a", *paths_a, "--b", *paths_b]) == 0
    output = capsys.readouterr().out
    assert "300 frames in 37.5 s, 8.0 fps, extended to 300 frames" in output


def test_a_short_run_is_left_out(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5)
    paths_b = write_counters_side(tmp_path, "b", [10000] * 4)
    paths_b += write_counters_side(tmp_path, "short", [10000], seconds=3)
    assert counters_main(paths_a, paths_b) == 0
    output = capsys.readouterr().out
    assert "left out, too short (ends at 3.0 s, before 4 s)" in output
    assert "verdict: rerun (5 vs 4)" in output
    # A slow run without --min-frames rows from the start is too short as well
    assert select_window([125000] * 300, 10, 40, 300, 15) == (
        "too short (221 frames from 10 s, 300 needed)"
    )


def test_an_info_identity_mismatch_is_refused(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path / "1", "a", [10000] * 5)
    paths_b = write_counters_side(tmp_path / "1", "b", [10000] * 5, render_path="fsi")
    assert counters_main(paths_a, paths_b) == 2
    assert "render_path differs: A ['host_rt'], B ['fsi']" in capsys.readouterr().err
    # The version, sha and configure time of the build may differ, the configuration may not
    other_build = "build: rexglue-v0.13.0.48-dev.g4567def-win-amd64-RelWithDebInfo@20261207_1200"
    paths_b = write_counters_side(tmp_path / "2", "b", [10000] * 5, build=other_build)
    assert counters_main(paths_a, paths_b) == 0
    debug_build = "build: rexglue-v0.13.0.47-dev.g0123abc-win-amd64-Debug@20261206_0025"
    paths_b = write_counters_side(tmp_path / "3", "b", [10000] * 5, build=debug_build)
    assert counters_main(paths_a, paths_b) == 2
    assert "build differs: A ['win-amd64-RelWithDebInfo'], B ['win-amd64-Debug']" in (
        capsys.readouterr().err
    )
    # A key one side lacks is a mismatch too
    paths_b = write_counters_side(tmp_path / "4", "b", [10000] * 5, driver_info=None)
    assert counters_main(paths_a, paths_b) == 2
    assert "driver_info differs: A ['1.0'], B ['(absent)']" in capsys.readouterr().err
    # A run without its run info is refused unless --no-info is given
    paths_b = write_counters_side(tmp_path / "5", "b", [10000] * 5, info=False)
    assert counters_main(paths_a, paths_b) == 2
    assert "has no run info file counters.csv.info" in capsys.readouterr().err
    assert counters_main(paths_a, paths_b, "--no-info") == 0
    assert "warning: the run info is not checked (--no-info)" in capsys.readouterr().out


def test_no_info_warns_about_a_run_info_it_cannot_read(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5)
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5)
    with open(f"{paths_b[0]}.info", "w", newline="", encoding="utf-8") as file:
        file.write("not,a,run,info\n")
    assert counters_main(paths_a, paths_b) == 1
    assert "no key,value header, not a run info file" in capsys.readouterr().err
    assert counters_main(paths_a, paths_b, "--no-info") == 0
    output = capsys.readouterr().out
    assert "warning: the run info is not read, its gauges are unknown: " in output
    assert "verdict: no regression" in output


def test_vary_allows_one_setting_and_refuses_another(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path / "1", "a", [10000] * 5)
    changes = {"setting.gpu.xenos.clear_memory_page_state": "true"}
    paths_b = write_counters_side(tmp_path / "1", "b", [10000] * 5, **changes)
    assert counters_main(paths_a, paths_b) == 2
    assert "setting.gpu.xenos.clear_memory_page_state differs" in capsys.readouterr().err
    vary = ["--vary", "gpu.xenos.clear_memory_page_state"]
    assert counters_main(paths_a, paths_b, *vary) == 0
    output = capsys.readouterr().out
    assert "varies setting.gpu.xenos.clear_memory_page_state: A (default) / B true" in output
    changes["setting.gpu.frame_limit"] = "60"
    paths_b = write_counters_side(tmp_path / "2", "b", [10000] * 5, **changes)
    assert counters_main(paths_a, paths_b, *vary) == 2
    error = capsys.readouterr().err
    assert "setting.gpu.frame_limit differs" in error
    assert "clear_memory_page_state" not in error
    # A run info key is varied by its own name
    paths_b = write_counters_side(tmp_path / "3", "b", [10000] * 5, present_mode="mailbox")
    assert counters_main(paths_a, paths_b, "--vary", "present_mode") == 0
    assert "varies present_mode: A immediate / B mailbox" in capsys.readouterr().out


def test_redacted_settings_are_not_compared(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5)
    changes = {
        "setting.app.user_root": None,
        "setting.app.cache_root": "<set>",
        "start_utc": "2026-12-07T01:02:03Z",
        "gauges": "active_threads;render_targets_live",
        "gpu_timing": "on",
    }
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5, **changes)
    assert counters_main(paths_a, paths_b) == 0
    output = capsys.readouterr().out
    assert "user_root" not in output
    assert "cache_root" not in output
    assert "counters_csv" not in output
    assert "warning: gpu_timing differs: A ['(absent)'], B ['on']" in output


def test_a_setting_default_on_one_side_only_is_a_mismatch(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5)
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5, **{"setting.gpu.vsync": None})
    assert counters_main(paths_a, paths_b) == 2
    assert "setting.gpu.vsync differs: A ['false'], B ['(default)']" in capsys.readouterr().err


def test_a_counters_side_with_runs_of_two_builds_is_refused(tmp_path, capsys):
    other_build = "build: rexglue-v0.13.0.48-dev.g4567def-win-amd64-RelWithDebInfo@20261207_1200"
    paths_a = write_counters_side(tmp_path / "1", "a", [10000] * 4)
    paths_a += write_counters_side(tmp_path / "2", "a", [10000], build=other_build)
    paths_b = write_counters_side(tmp_path / "1", "b", [10000] * 5, build=other_build)
    assert counters_main(paths_a, paths_b) == 2
    error = capsys.readouterr().err
    assert "a side holds runs of more than one build" in error
    assert "build of A: ['0.13.0.47-dev.g0123abc', '0.13.0.48-dev.g4567def']" in error


def test_an_unlisted_info_key_is_refused_unless_varied(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5, extra_key="1")
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5, extra_key="2")
    assert counters_main(paths_a, paths_b) == 2
    assert "extra_key differs: A ['1'], B ['2']" in capsys.readouterr().err
    assert counters_main(paths_a, paths_b, "--vary", "extra_key") == 0
    output = capsys.readouterr().out
    assert "varies extra_key: A 1 / B 2" in output
    assert "matches no key" not in output
    # A --vary name that matches no key only warns
    assert counters_main(paths_a, paths_b, "--vary", "extra_key", "--vary", "no_such_key") == 0
    assert "warning: --vary no_such_key matches no key of the run info" in (
        capsys.readouterr().out
    )


def test_a_counters_file_in_both_sides_or_too_many_runs_is_a_usage_error(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5)
    paths_b = write_counters_side(tmp_path, "b", [10000] * 4) + paths_a[:1]
    assert counters_main(paths_a, paths_b) == 1
    assert "a file is in both A and B" in capsys.readouterr().err
    paths_b = write_counters_side(tmp_path, "many", [10000] * 13, seconds=0.1)
    assert counters_main(paths_a, paths_b) == 1
    assert "B has 13 runs, the exact test takes at most 12" in capsys.readouterr().err


def test_a_workload_mismatch_warns_and_target_excludes_it(tmp_path, capsys):
    counters = {"texture_cache_misses": 4}
    paths_a = write_counters_side(tmp_path / "1", "a", [10000] * 5, counters=counters)
    counters = {"draw_calls": 101, "texture_cache_misses": 5}
    paths_b = write_counters_side(tmp_path / "1", "b", [10000] * 5, counters=counters)
    assert counters_main(paths_a, paths_b) == 0
    output = capsys.readouterr().out
    assert "warning: the workload differs, check that A and B ran the same scene: " in output
    assert "draw_calls A 100 / B 101" in output
    assert "texture_cache_misses A" not in output
    assert counters_main(paths_a, paths_b, "--workload", "texture_cache_misses") == 0
    assert "draw_calls A 100 / B 101, texture_cache_misses A 4 / B 5" in capsys.readouterr().out
    assert counters_main(paths_a, paths_b, "--target", "draw_calls") == 0
    output = capsys.readouterr().out
    assert "workload differs" not in output
    assert "median:draw_calls" in output


def test_frame_time_verdicts_follow_plan_2_4(tmp_path):
    a = [10000, 10010, 10020, 10030, 10040]
    cases = {
        # every B below every A and 3% faster
        "faster": [9700, 9710, 9720, 9730, 9740],
        # 1% faster with U = 0 is not faster
        "no regression": [9900, 9910, 9920, 9930, 9940],
        "slower": [10300, 10310, 10320, 10330, 10340],
    }
    for expected, b in cases.items():
        folder = tmp_path / expected.replace(" ", "_")
        comparison = compare_counter_paths(
            write_counters_side(folder, "a", a), write_counters_side(folder, "b", b)
        )
        assert comparison.verdict == expected
    # 1% slower median is no regression
    folder = tmp_path / "small_loss"
    comparison = compare_counter_paths(
        write_counters_side(folder, "a", a), write_counters_side(folder, "b", [10100] * 5)
    )
    assert comparison.verdict == "no regression"
    # An equal median with a p99 10% above A is slower
    folder = tmp_path / "p99"
    hitches = ([10000] * 96 + [11000] * 4) * 5
    comparison = compare_counter_paths(
        write_counters_side(folder, "a", [10000] * 5),
        [write_counters(folder / f"b-{index}", hitches) for index in range(5)],
    )
    assert comparison.metrics["median:frame_time_us"].ratio == 1.0
    assert abs(comparison.metrics["p99:frame_time_us"].ratio - 1.1) < 1e-9
    assert comparison.verdict == "slower"


def table_row(output, metric):
    """Returns the cells after the name of one metric row of the table."""
    for line in output.splitlines():
        if line.split(" ", 1)[0] == metric:
            return line.split()[1:]
    raise AssertionError(f"no row {metric} in:\n{output}")


def test_total_sums_every_row_from_frame_zero(tmp_path, capsys):
    # 500 rows; the misses all fall before the 1 s window starts
    misses = [3, 2] + [0] * 48 + [1] + [0] * 449
    counters = {"pipeline_cache_misses": misses}
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5, counters=counters)
    counters = {"pipeline_cache_misses": [2, 1] + [0] * 498}
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5, counters=counters)
    comparison = compare_counter_paths(paths_a, paths_b)
    assert comparison.metrics["total:pipeline_cache_misses"].values_a == [6] * 5
    assert comparison.metrics["total:pipeline_cache_misses"].values_b == [3] * 5
    assert comparison.metrics["median:pipeline_cache_misses"].values_a == [0] * 5
    assert comparison.metrics["total:pipeline_cache_misses"].verdict == ""
    assert counters_main(paths_a, paths_b, "--metric", "total:pipeline_cache_misses") == 0
    fields = table_row(capsys.readouterr().out, "total:pipeline_cache_misses")
    assert fields == ["6", "0", "3", "0", "0.500", "0", "0.0079", "faster"]
    assert counters_main(paths_a, paths_b, "--metric", "sum:pipeline_cache_misses") == 1
    assert "--metric takes KIND:COUNTER" in capsys.readouterr().err
    assert counters_main(paths_a, paths_b, "--metric", "total:descriptor_writes") == 1
    assert "descriptor_writes is not in every run" in capsys.readouterr().err


def test_last_and_max_for_gauges_from_info(tmp_path):
    # Live render targets peak at 9 before the 1-4 s window, stay 4 in it and end at 6 after it
    live = [9 if index == 50 else 6 if index >= 399 else 4 for index in range(500)]
    counters = {"render_targets_live": live}
    metrics = [("max", "render_targets_live"), ("total", "render_targets_live")]
    for folder, gauges in (("1", "active_threads;render_targets_live"), ("2", None)):
        paths_a = write_counters_side(
            tmp_path / folder, "a", [10000] * 5, counters=counters, gauges=gauges
        )
        paths_b = write_counters_side(
            tmp_path / folder, "b", [10000] * 5, counters=counters, gauges=gauges
        )
        comparison = compare_counter_paths(paths_a, paths_b, metrics=metrics)
        assert comparison.metrics["last:render_targets_live"].values_a == [6] * 5
        assert comparison.metrics["max:render_targets_live"].verdict == "no regression"
        if gauges:
            assert comparison.metrics["max:render_targets_live"].values_a == [9] * 5
            assert comparison.warnings == ["total:render_targets_live sums a gauge"]
        else:
            assert "total:render_targets_live sums a gauge" not in comparison.warnings
            # Without the gauges key the counter is an accumulator, and its max is in the window
            assert comparison.metrics["max:render_targets_live"].values_a == [4] * 5
            assert "10 run(s) name no gauges in their run info" in comparison.warnings[0]


def test_metric_verdict_with_zero_baseline_uses_u_only(tmp_path, capsys):
    name = "pipelines_created_on_gpu_thread"
    paths_a = write_counters_side(tmp_path / "1", "a", [10000] * 5, counters={name: 0})
    # One B run creates a pipeline
    paths_b = [
        write_counters(
            tmp_path / "1" / f"b-{index}",
            [10000] * 500,
            counters={name: [1 if index == 0 else 0] + [0] * 499},
        )
        for index in range(5)
    ]
    comparison = compare_counter_paths(paths_a, paths_b)
    assert comparison.metrics[f"total:{name}"].ratio is None
    assert comparison.metrics[f"total:{name}"].verdict == ""
    assert counters_main(paths_a, paths_b, "--metric", f"total:{name}") == 0
    fields = table_row(capsys.readouterr().out, f"total:{name}")
    assert fields == ["0", "0", "0", "0", "n/a", "15", "1.0000", "no", "regression"]
    # Every B run creates one, which U alone calls slower
    paths_b = write_counters_side(tmp_path / "2", "b", [10000] * 5, counters={name: 1})
    comparison = compare_counter_paths(paths_a, paths_b, metrics=[("total", name)])
    assert comparison.metrics[f"total:{name}"].verdict == "slower"


def test_target_counter_is_left_out_of_the_workload_check(tmp_path, capsys):
    paths_a = write_counters_side(tmp_path, "a", [10000] * 5, counters={"descriptor_writes": 50})
    paths_b = write_counters_side(tmp_path, "b", [10000] * 5, counters={"descriptor_writes": 40})
    workload = ["--workload", "descriptor_writes"]
    assert counters_main(paths_a, paths_b, *workload) == 0
    assert "descriptor_writes A 50 / B 40" in capsys.readouterr().out
    # The target gets a verdict on its median
    target = ["--target", "descriptor_writes"]
    assert counters_main(paths_a, paths_b, *workload, *target) == 0
    output = capsys.readouterr().out
    assert "workload differs" not in output
    assert table_row(output, "median:descriptor_writes")[-3:] == ["0", "0.0079", "faster"]
    # A --metric on the target is judged instead of its median
    metric = ["--metric", "total:descriptor_writes"]
    assert counters_main(paths_a, paths_b, *workload, *target, *metric) == 0
    output = capsys.readouterr().out
    assert table_row(output, "median:descriptor_writes")[-1] == "0.800"
    assert table_row(output, "total:descriptor_writes")[-1] == "faster"
