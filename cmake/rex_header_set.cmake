# rex_target_headers(<target> [TOP] [DIRS <folder>...] [EXCLUDE <file>...] [FILES <file>...]
#                    [GENERATED <file>...])
# declares the public headers a library owns as its PUBLIC HEADERS file set. With
# REXGLUE_VERIFY_HEADERS ON, CMake also creates the targets that compile each header alone against
# the usage requirements of the library. TOP takes the headers directly in include/rex, DIRS the
# headers below each named folder of include/rex, and GENERATED the headers CMake writes to the
# build include directory, given relative to it. EXCLUDE leaves headers out of TOP and DIRS and
# FILES adds single headers, both given relative to include/rex.
function (rex_target_headers target)
  cmake_parse_arguments(ARG "TOP" "" "DIRS;EXCLUDE;FILES;GENERATED" ${ARGN})
  set(headers "")
  set(base_dirs "${REXGLUE_ROOT}/include")
  if (ARG_TOP)
    file(GLOB found CONFIGURE_DEPENDS "${REXGLUE_ROOT}/include/rex/*.h")
    list(APPEND headers ${found})
  endif ()
  foreach (dir IN LISTS ARG_DIRS)
    file(GLOB_RECURSE found CONFIGURE_DEPENDS "${REXGLUE_ROOT}/include/rex/${dir}/*.h")
    list(APPEND headers ${found})
  endforeach ()
  foreach (file IN LISTS ARG_EXCLUDE)
    list(REMOVE_ITEM headers "${REXGLUE_ROOT}/include/rex/${file}")
  endforeach ()
  foreach (file IN LISTS ARG_FILES)
    list(APPEND headers "${REXGLUE_ROOT}/include/rex/${file}")
  endforeach ()
  set(owned ${headers})
  if (ARG_GENERATED)
    list(APPEND base_dirs "${PROJECT_BINARY_DIR}/include")
    foreach (file IN LISTS ARG_GENERATED)
      list(APPEND headers "${PROJECT_BINARY_DIR}/include/${file}")
    endforeach ()
  endif ()
  target_sources(${target} PUBLIC FILE_SET HEADERS BASE_DIRS ${base_dirs} FILES ${headers})
  if (REXGLUE_VERIFY_HEADERS)
    set_target_properties(${target} PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
  endif ()
  set_property(GLOBAL APPEND PROPERTY REXGLUE_HEADER_SET_FILES ${owned})
endfunction ()
