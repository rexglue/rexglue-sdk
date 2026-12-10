cmake_minimum_required(VERSION 3.25)

set(ENV{REX_VARIANT_PROJECT_DIR} "${PROJECT_DIR}")
execute_process(
  COMMAND "${UNIT_TESTS}" "The project with two variants is written*"
  WORKING_DIRECTORY "${UNIT_TESTS_DIR}"
  RESULT_VARIABLE _written
)
if (NOT _written EQUAL 0)
  message(FATAL_ERROR "the variant project was not written (${_written})")
endif ()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config "${CONFIG}" --target
          variants-generated-tests RESULT_VARIABLE _built
)
if (NOT _built EQUAL 0)
  message(FATAL_ERROR "the generated variants did not compile with the hooks (${_built})")
endif ()
execute_process(
  COMMAND "${TESTS}"
  RESULT_VARIABLE _ran
  OUTPUT_VARIABLE _output
  ERROR_VARIABLE _output
)
if (NOT _ran EQUAL 0)
  message(FATAL_ERROR "the generated variants ran wrong (${_ran}): ${_output}")
endif ()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config "${CONFIG}" --target
          variants-missing-function
  RESULT_VARIABLE _missing
  OUTPUT_VARIABLE _missing_output
  ERROR_VARIABLE _missing_output
)
if (_missing EQUAL 0)
  message(FATAL_ERROR "a hook on a function that a variant lacks linked")
endif ()
if (_missing_output MATCHES "MidStep")
  message(FATAL_ERROR "the missing function link fails on a hook body too: ${_missing_output}")
endif ()
if (NOT _missing_output MATCHES "global_extra")
  message(FATAL_ERROR "the link error does not name the missing function: ${_missing_output}")
endif ()
execute_process(
  COMMAND "${CMAKE_COMMAND}" --build "${BUILD_DIR}" --config "${CONFIG}" --target
          variants-missing-sub-function
  RESULT_VARIABLE _missing_sub
  OUTPUT_VARIABLE _missing_sub_output
  ERROR_VARIABLE _missing_sub_output
)
if (_missing_sub EQUAL 0)
  message(FATAL_ERROR "a hook on an unnamed function linked")
endif ()
if (_missing_sub_output MATCHES "MidStep")
  message(FATAL_ERROR "the sub_ link fails on a hook body too: ${_missing_sub_output}")
endif ()
if (NOT _missing_sub_output MATCHES "rex_named_global_sub_82001000")
  message(FATAL_ERROR "the link error does not name the marker: ${_missing_sub_output}")
endif ()
