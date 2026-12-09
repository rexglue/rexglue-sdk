# Installs the SDK build tree once into a new folder and twice into another. The second install
# into the other folder moves no file time and leaves no .rexold. The two folders hold the same
# files with the same content. It needs every target built.
# Run with cmake -DBUILD_DIR=<folder> -DCONFIG=<name> -DWORK_DIR=<folder> -P install_sdk.cmake

cmake_minimum_required(VERSION 3.25)

set(_twice "${WORK_DIR}/twice")
set(_once "${WORK_DIR}/once")
file(REMOVE_RECURSE "${WORK_DIR}")

# registry_key(<prefix> <out_var>) sets out_var to the name the install rule gives the prefix in the
# user package registry.
function (registry_key prefix out_var)
  cmake_path(ABSOLUTE_PATH prefix NORMALIZE OUTPUT_VARIABLE _absolute)
  if (CMAKE_HOST_WIN32)
    string(TOLOWER "${_absolute}" _absolute)
  endif ()
  string(MD5 _hash "${_absolute}")
  set(${out_var}
      "${_hash}"
      PARENT_SCOPE
  )
endfunction ()

# is_registered(<prefix> <out_var>) sets out_var to TRUE when the user package registry holds the
# prefix.
function (is_registered prefix out_var)
  registry_key("${prefix}" _hash)
  if (CMAKE_HOST_WIN32)
    execute_process(
      COMMAND reg query "HKCU\\Software\\Kitware\\CMake\\Packages\\rexglue" /v "${_hash}"
      RESULT_VARIABLE _result
      OUTPUT_QUIET ERROR_QUIET
    )
    if (_result EQUAL 0)
      set(${out_var}
          TRUE
          PARENT_SCOPE
      )
    else ()
      set(${out_var}
          FALSE
          PARENT_SCOPE
      )
    endif ()
  elseif (EXISTS "$ENV{HOME}/.cmake/packages/rexglue/${_hash}")
    set(${out_var}
        TRUE
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        FALSE
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# unregister(<prefix>) removes the entry that an install of the prefix adds to the user package
# registry, so a later find_package(rexglue) cannot resolve to a folder of this test.
function (unregister prefix)
  registry_key("${prefix}" _hash)
  if (CMAKE_HOST_WIN32)
    execute_process(
      COMMAND reg delete "HKCU\\Software\\Kitware\\CMake\\Packages\\rexglue" /v "${_hash}" /f
      OUTPUT_QUIET ERROR_QUIET
    )
  else ()
    file(REMOVE "$ENV{HOME}/.cmake/packages/rexglue/${_hash}")
  endif ()
endfunction ()

# milliseconds(<out_var>) sets out_var to the time of day in milliseconds.
function (milliseconds out_var)
  string(TIMESTAMP _seconds "%s")
  string(TIMESTAMP _micro "%f")
  math(EXPR _value "${_seconds} * 1000 + ${_micro} / 1000")
  set(${out_var}
      ${_value}
      PARENT_SCOPE
  )
endfunction ()

# install_into(<prefix> <label>) installs the build tree and reports the time it took.
function (install_into prefix label)
  milliseconds(_start)
  execute_process(
    COMMAND ${CMAKE_COMMAND} --install "${BUILD_DIR}" --config "${CONFIG}" --prefix "${prefix}"
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _output
    ERROR_VARIABLE _output
  )
  milliseconds(_end)
  if (NOT _result EQUAL 0)
    unregister("${_twice}")
    unregister("${_once}")
    message(FATAL_ERROR "The install of ${label} failed with ${_result}\n${_output}")
  endif ()
  math(EXPR _elapsed "${_end} - ${_start}")
  message(STATUS "install ${label}: ${_elapsed} ms")
  set(INSTALL_MS_${label}
      ${_elapsed}
      PARENT_SCOPE
  )
endfunction ()

install_into("${_once}" once)
install_into("${_twice}" first)
execute_process(COMMAND ${CMAKE_COMMAND} -E sleep 2)
file(TOUCH "${WORK_DIR}/marker")
execute_process(COMMAND ${CMAKE_COMMAND} -E sleep 2)
install_into("${_twice}" second)

file(
  GLOB_RECURSE _twice_files
  LIST_DIRECTORIES false
  RELATIVE "${_twice}"
  "${_twice}/*"
)
file(
  GLOB_RECURSE _once_files
  LIST_DIRECTORIES false
  RELATIVE "${_once}"
  "${_once}/*"
)
list(SORT _twice_files)
list(SORT _once_files)
if (NOT _twice_files STREQUAL _once_files)
  message(SEND_ERROR "The two installs hold different files")
endif ()
list(LENGTH _twice_files _count)
if (_count LESS 100)
  message(SEND_ERROR "The install holds only ${_count} files")
endif ()

foreach (_file IN LISTS _twice_files)
  if (_file MATCHES "\.rexold($|/)")
    message(SEND_ERROR "The install leaves ${_file}")
  endif ()
  if (EXISTS "${_once}/${_file}")
    file(SHA256 "${_twice}/${_file}" _twice_hash)
    file(SHA256 "${_once}/${_file}" _once_hash)
    if (NOT _twice_hash STREQUAL _once_hash)
      message(SEND_ERROR "${_file} differs between the installs")
    endif ()
  endif ()
  # The install rules of SDL3 rewrite its shared library (RPATH) on every install.
  if (NOT _file MATCHES "(^|/)(lib)?SDL3[^/]*\.(dll|so|dylib)")
    if ("${_twice}/${_file}" IS_NEWER_THAN "${WORK_DIR}/marker")
      message(SEND_ERROR "${_file} moved in the second install")
    endif ()
  endif ()
endforeach ()

message(STATUS "files ${_count}")
message(STATUS "once ${INSTALL_MS_once} ms, first ${INSTALL_MS_first} ms")
message(STATUS "second ${INSTALL_MS_second} ms")

foreach (_prefix IN ITEMS "${_twice}" "${_once}")
  is_registered("${_prefix}" _registered)
  if (NOT _registered)
    message(SEND_ERROR "The install does not register ${_prefix} under the expected name")
  endif ()
  unregister("${_prefix}")
  is_registered("${_prefix}" _registered)
  if (_registered)
    message(SEND_ERROR "The registry entry of ${_prefix} stays after the test")
  endif ()
endforeach ()
