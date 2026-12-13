cmake_minimum_required(VERSION 3.25)

set(ENV{REX_VARIANT_SINGLE_PROJECT_DIR} "${PROJECT_DIR}")
execute_process(
  COMMAND "${UNIT_TESTS}" "The project with one variant is written*"
  WORKING_DIRECTORY "${UNIT_TESTS_DIR}"
  RESULT_VARIABLE _written
)
if (NOT _written EQUAL 0)
  message(FATAL_ERROR "the single variant project was not written (${_written})")
endif ()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config "${CONFIG}" --target
          variants-single-tests RESULT_VARIABLE _built
)
if (NOT _built EQUAL 0)
  message(FATAL_ERROR "the single variant code did not compile with the hook (${_built})")
endif ()
execute_process(
  COMMAND "${TESTS}"
  RESULT_VARIABLE _ran
  OUTPUT_VARIABLE _output
  ERROR_VARIABLE _output
)
if (NOT _ran EQUAL 0)
  message(FATAL_ERROR "the single variant code ran wrong (${_ran}): ${_output}")
endif ()
