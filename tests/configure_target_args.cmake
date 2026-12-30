# Configures a project with placeholder module targets that calls rexglue_configure_target, or
# rexglue_setup_target when SETUP is ON, with the arguments. Run with
# cmake -DREXGLUE_ROOT=<root> -DWORK_DIR=<folder> -DGENERATOR=<generator>
# -DMAKE_PROGRAM=<program> -DARGS=<arguments, as a list> [-DSETUP=ON] -P.
cmake_minimum_required(VERSION 3.25)

file(REMOVE_RECURSE "${WORK_DIR}")
set(_project
    [[
cmake_minimum_required(VERSION 3.25)
project(configure_target_args NONE)

include("@REXGLUE_ROOT@/cmake/rexglue_module.cmake")
include("@REXGLUE_ROOT@/cmake/rexglue_project.cmake")

# rex::<name> with the properties after it
function (add_placeholder_module name)
  add_library(rex::${name} INTERFACE IMPORTED GLOBAL)
  _rexglue_set_module_properties(rex::${name} ${ARGN})
endfunction ()

add_placeholder_module(filesystem KEEP_ON_RELOAD)
add_placeholder_module(kernel KEEP_ON_RELOAD REQUIRES_MODULES rexfilesystem)
add_placeholder_module(apu)
add_placeholder_module(ui REQUIRES_MODULES rexapu)
add_placeholder_module(other-apu REPLACES_MODULE rexapu)
add_placeholder_module(second-apu REPLACES_MODULE rexapu)
_rexglue_add_unsupported_module(rex::elsewhere SUPPORTED_PLATFORMS Elsewhere)
add_library(rex::filesystem-alias ALIAS rex::filesystem)
add_library(rex::plain INTERFACE IMPORTED GLOBAL)
foreach (name IN ITEMS same-name same_name)
  add_placeholder_module(${name})
  set_property(TARGET rex::${name} PROPERTY REXGLUE_MODULE_COMPILED_IN TRUE)
endforeach ()

if (SETUP)
  set_property(GLOBAL PROPERTY REXGLUE_PROJECT_NAME unused)
  rexglue_setup_target(unused ${ARGS})
else ()
  rexglue_configure_target(unused ${ARGS})
endif ()
]]
)
string(CONFIGURE "${_project}" _project @ONLY)
file(WRITE "${WORK_DIR}/source/CMakeLists.txt" "${_project}")
execute_process(
  COMMAND ${CMAKE_COMMAND} -S "${WORK_DIR}/source" -B "${WORK_DIR}/build" -G "${GENERATOR}"
          "-DCMAKE_MAKE_PROGRAM=${MAKE_PROGRAM}" "-DARGS=${ARGS}" "-DSETUP=${SETUP}" OUTPUT_QUIET
)
