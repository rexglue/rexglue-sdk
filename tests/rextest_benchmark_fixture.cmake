# Checks that rextest_benchmark.cmake turns a fixed Catch2 XML file into the expected CSV. Run with
# cmake -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -P.
cmake_minimum_required(VERSION 3.25)

foreach (_required IN ITEMS REXGLUE_ROOT WORK_DIR)
  if (NOT DEFINED ${_required})
    message(FATAL_ERROR "usage: -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -P <this file>")
  endif ()
endforeach ()

set(FIXTURE_DIR "${REXGLUE_ROOT}/tests/fixtures/rextest_benchmark")
set(ACTUAL_CSV "${WORK_DIR}/actual.csv")
set(EXPECTED_CSV "${FIXTURE_DIR}/expected.csv")
file(REMOVE "${ACTUAL_CSV}")

# The CPU name holds a comma, so the quoting of host columns is checked too
execute_process(
  COMMAND
    "${CMAKE_COMMAND}" "-DINPUT_XML=${FIXTURE_DIR}/catch2.xml" "-DCSV_OUT=${ACTUAL_CSV}"
    -DCONFIG=Release -DSDK_VERSION=0.0.0-fixture "-DCOMPILER=Clang 20.1.8"
    -DHOST_OVERRIDE_COMMIT=0123abc -DHOST_OVERRIDE_COMMIT_DIRTY=0
    -DHOST_OVERRIDE_RUN_UTC=2026-01-02T03:04:05Z "-DHOST_OVERRIDE_CPU=Fixture CPU, 8 cores"
    -DHOST_OVERRIDE_LOGICAL_CORES=8 -DHOST_OVERRIDE_MEMORY_MB=16384 -DHOST_OVERRIDE_OS=Windows
    "-DHOST_OVERRIDE_OS_VERSION= Professional" -DHOST_OVERRIDE_OS_BUILD=26300
    -DHOST_OVERRIDE_ARCH=AMD64 -DHOST_OVERRIDE_ARCH_NORM=x86_64 -DHOST_OVERRIDE_PRIORITY=high
    -DHOST_OVERRIDE_POWER_SOURCE=ac
    "-DHOST_OVERRIDE_POWER_PROFILE=scheme:balanced overlay:best_performance"
    -DHOST_OVERRIDE_CPU_GOVERNOR=n/a -P "${REXGLUE_ROOT}/cmake/rextest_benchmark.cmake"
  RESULT_VARIABLE RUN_RESULT
  OUTPUT_VARIABLE RUN_OUTPUT
  ERROR_VARIABLE RUN_OUTPUT
)
if (NOT RUN_RESULT EQUAL 0)
  message(FATAL_ERROR "rextest_benchmark.cmake failed with ${RUN_RESULT}:\n${RUN_OUTPUT}")
endif ()

execute_process(
  COMMAND "${CMAKE_COMMAND}" -E compare_files --ignore-eol "${ACTUAL_CSV}" "${EXPECTED_CSV}"
  RESULT_VARIABLE COMPARE_RESULT
)
if (NOT COMPARE_RESULT EQUAL 0)
  file(READ "${ACTUAL_CSV}" ACTUAL_TEXT)
  file(READ "${EXPECTED_CSV}" EXPECTED_TEXT)
  message(FATAL_ERROR "The CSV differs from the fixture.\nactual (${ACTUAL_CSV}):\n${ACTUAL_TEXT}"
                      "\nexpected (${EXPECTED_CSV}):\n${EXPECTED_TEXT}"
  )
endif ()
