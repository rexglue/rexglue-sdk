# cmake -DRECORD=<file> -DSTAMP=<file> -P rexglue_codegen_check.cmake
# Touches STAMP when it is missing or when a generated list differs from the one the last configure
# read. RECORD holds the hash of each list, written by _rexglue_record_generated_list.
function (_rexglue_check_generated_list list recorded_hash)
  set(_hash missing)
  if (EXISTS "${list}")
    file(SHA256 "${list}" _hash)
  endif ()
  if (NOT _hash STREQUAL recorded_hash)
    set_property(GLOBAL PROPERTY REXGLUE_GENERATED_LISTS_CHANGED TRUE)
  endif ()
endfunction ()

include("${RECORD}")
get_property(_changed GLOBAL PROPERTY REXGLUE_GENERATED_LISTS_CHANGED)
if (_changed OR NOT EXISTS "${STAMP}")
  file(TOUCH "${STAMP}")
endif ()
