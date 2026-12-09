# Installs a small set of files three times into one folder and checks the content and the file
# times after each install. The fixture project runs the same rules as the SDK install, through
# rexglue_install_times_begin and rexglue_install_times_end.
# Run with cmake -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -DGENERATOR=<name>
# -DMAKE_PROGRAM=<path> -P install_times.cmake

cmake_minimum_required(VERSION 3.25)

set(_source "${WORK_DIR}/source")
set(_staged "${WORK_DIR}/staged")
set(_build "${WORK_DIR}/build")
set(_prefix "${WORK_DIR}/prefix")
set(_installed "${_prefix}/include/rex")
set(_package "${_prefix}/lib/cmake/package")

# run_step(<command>...) fails the test when the command fails.
function (run_step)
  execute_process(
    COMMAND ${ARGN}
    RESULT_VARIABLE _result
    OUTPUT_VARIABLE _output
    ERROR_VARIABLE _output
  )
  if (NOT _result EQUAL 0)
    message(FATAL_ERROR "${ARGN} failed with ${_result}\n${_output}")
  endif ()
endfunction ()

# wait() lets the file times of the next step differ from the previous step.
function (wait)
  run_step(${CMAKE_COMMAND} -E sleep 2)
endfunction ()

# install_now() runs the install of the fixture project.
function (install_now)
  run_step(${CMAKE_COMMAND} --install "${_build}" --prefix "${_prefix}")
endfunction ()

# require(<message> <condition>...) reports the message when the condition is false.
function (require message)
  if (${ARGN})
    return()
  endif ()
  message(SEND_ERROR "${message}")
endfunction ()

# check_file(<path> <content> <marker> <moves>) checks the content of a file. A file that moves
# is not older than the marker and one that does not move is not newer than it.
function (check_file path content marker moves)
  file(READ "${path}" _actual)
  require("${path} holds the wrong content" "${_actual}" STREQUAL "${content}")
  if (moves)
    require("${path} is older than the install that wrote it" "${path}" IS_NEWER_THAN "${marker}")
  else ()
    require("${path} moved with the same content" NOT "${path}" IS_NEWER_THAN "${marker}")
  endif ()
endfunction ()

file(REMOVE_RECURSE "${WORK_DIR}")

# The second content of each changing file is written first, so it gets an older time than the
# first install.
file(WRITE "${_staged}/rex/changed.h" "// changed 2\n")
file(WRITE "${_staged}/extra.h" "// extra 2\n")
file(WRITE "${_staged}/package/package.cmake" "# package 2\n")
wait()

file(WRITE "${_source}/rex/same.h" "// same\n")
file(WRITE "${_source}/rex/touched.h" "// touched\n")
file(WRITE "${_source}/rex/changed.h" "// changed 1\n")
file(WRITE "${_source}/rex/removed.h" "// removed\n")
file(WRITE "${_source}/extra.h" "// extra 1\n")
file(WRITE "${_source}/extra_same.h" "// extra same\n")
file(WRITE "${_source}/package/package.cmake" "# package 1\n")
file(WRITE "${_source}/package/package_same.cmake" "# package same\n")
wait()

run_step(
  ${CMAKE_COMMAND}
  -S
  "${REXGLUE_ROOT}/tests/install_times/project"
  -B
  "${_build}"
  -G
  "${GENERATOR}"
  "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}"
  "-DREXGLUE_ROOT=${REXGLUE_ROOT}"
  "-DSOURCE_DIR=${_source}"
)
install_now()
wait()
file(WRITE "${_package}/other.cmake" "# another configuration\n")
wait()
set(_after_first "${WORK_DIR}/after_first_install")
file(TOUCH "${_after_first}")
wait()

# Each changing file has new content and a time older than its installed copy. touched.h has the
# same content and a newer time. removed.h is gone and added.h is new.
foreach (_relative IN ITEMS rex/changed.h extra.h package/package.cmake)
  get_filename_component(_folder "${_source}/${_relative}" DIRECTORY)
  file(COPY "${_staged}/${_relative}" DESTINATION "${_folder}")
endforeach ()
file(TOUCH "${_source}/rex/touched.h")
file(REMOVE "${_source}/rex/removed.h")
file(WRITE "${_source}/rex/added.h" "// added\n")
require("The fixture does not hold a changed header that is older than its installed copy" NOT
        "${_source}/rex/changed.h" IS_NEWER_THAN "${_installed}/changed.h"
)
wait()

set(_marker "${WORK_DIR}/second_install")
file(TOUCH "${_marker}")
install_now()

check_file("${_installed}/changed.h" "// changed 2\n" "${_marker}" TRUE)
check_file("${_installed}/added.h" "// added\n" "${_marker}" TRUE)
check_file("${_prefix}/include/extra.h" "// extra 2\n" "${_marker}" TRUE)
check_file("${_package}/package.cmake" "# package 2\n" "${_marker}" TRUE)
check_file("${_installed}/same.h" "// same\n" "${_after_first}" FALSE)
check_file("${_installed}/touched.h" "// touched\n" "${_after_first}" FALSE)
check_file("${_prefix}/include/extra_same.h" "// extra same\n" "${_after_first}" FALSE)
check_file("${_package}/package_same.cmake" "# package same\n" "${_after_first}" FALSE)
require("removed.h stays in the install" NOT EXISTS "${_installed}/removed.h")
check_file("${_package}/other.cmake" "# another configuration\n" "${_after_first}" FALSE)

wait()
set(_third "${WORK_DIR}/third_install")
file(TOUCH "${_third}")
install_now()
check_file("${_installed}/changed.h" "// changed 2\n" "${_third}" FALSE)
check_file("${_installed}/added.h" "// added\n" "${_third}" FALSE)
check_file("${_installed}/same.h" "// same\n" "${_third}" FALSE)
check_file("${_installed}/touched.h" "// touched\n" "${_third}" FALSE)
check_file("${_prefix}/include/extra.h" "// extra 2\n" "${_third}" FALSE)
check_file("${_package}/package.cmake" "# package 2\n" "${_third}" FALSE)
check_file("${_package}/package_same.cmake" "# package same\n" "${_third}" FALSE)
check_file("${_package}/other.cmake" "# another configuration\n" "${_third}" FALSE)
file(GLOB_RECURSE _left "${_prefix}/*.rexold")
file(GLOB _left_folders "${_prefix}/*/*.rexold")
if (_left OR _left_folders)
  message(SEND_ERROR "The install leaves a .rexold copy: ${_left} ${_left_folders}")
endif ()

# A move that fails leaves the install as it was. The entry "blocked/" is moved into itself, which
# fails like a move of a folder that a program holds open. The entry before it has moved.
set(_roll "${WORK_DIR}/rollback")
file(WRITE "${_roll}/first/file.h" "// first\n")
file(WRITE "${_roll}/blocked/file.h" "// blocked\n")
wait()
file(TOUCH "${_roll}/marker")
wait()
execute_process(
  COMMAND ${CMAKE_COMMAND} "-DREXGLUE_ROOT=${REXGLUE_ROOT}" "-DROOT=${_roll}" -P
          "${REXGLUE_ROOT}/tests/install_times/hold_blocked.cmake"
  RESULT_VARIABLE _result
  OUTPUT_VARIABLE _output
  ERROR_VARIABLE _output
)
require("The install does not stop when a move fails" NOT _result EQUAL 0)
if (NOT _output MATCHES "blocked/")
  message(SEND_ERROR "The error does not name the blocked path: ${_output}")
endif ()
if (NOT _output MATCHES "holds[ \n]+a[ \n]+file")
  message(SEND_ERROR "The error does not state that a program holds the path: ${_output}")
endif ()
check_file("${_roll}/first/file.h" "// first\n" "${_roll}/marker" FALSE)
check_file("${_roll}/blocked/file.h" "// blocked\n" "${_roll}/marker" FALSE)
require("The failed install leaves first.rexold" NOT EXISTS "${_roll}/first.rexold")
