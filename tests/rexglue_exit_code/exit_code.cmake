# Runs the rexglue tool with ARGS and fails unless it ends with the exit code EXPECTED.
#   -DTOOL=<path to rexglue> -DARGS=<arguments, separated by ;> -DEXPECTED=<exit code>

execute_process(
  COMMAND ${TOOL} ${ARGS}
  RESULT_VARIABLE code
  OUTPUT_QUIET ERROR_QUIET
)
if (NOT code STREQUAL EXPECTED)
  message(FATAL_ERROR "rexglue ${ARGS} ended with ${code}, expected ${EXPECTED}")
endif ()
