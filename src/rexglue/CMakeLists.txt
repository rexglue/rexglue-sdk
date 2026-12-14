add_library(
  rexglue-objects OBJECT
  ui/ui.cpp
  ui/progress.cpp
  command/init_command.cpp
  command/test_spec.cpp
  command/project_scan.cpp
  command/test_recompiler.cpp
  command/package_registry.cpp
  command/shadergen_layout.cpp
  command/shadergen_build.cpp
  command/dxc_tool.cpp
  command/run_process.cpp
  command/shadergen_cache.cpp
  command/shadergen_shared.cpp
  command/manifest_shaders.cpp
)
target_include_directories(
  rexglue-objects PRIVATE ${REXGLUE_ROOT}/src ${REXGLUE_ROOT}/thirdparty/disasm
)
target_include_directories(
  rexglue-objects SYSTEM PRIVATE ${REXGLUE_ROOT}/thirdparty/cli11/include
                                 $<TARGET_PROPERTY:smolv,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(rexglue-objects PRIVATE rexcodegen tomlplusplus zstd-compress)
rex_target_pch(rexglue-objects <CLI/CLI.hpp>)

add_executable(
  rexglue main.cpp command/codegen_command.cpp command/vfs_command.cpp command/list_command.cpp
          command/shadergen_command.cpp $<TARGET_OBJECTS:rexglue-objects>
)

rexglue_link_host_allocator(rexglue)
rex_config_postfix(rexglue)
rexglue_add_version_resource(rexglue DESCRIPTION "ReXGlue recompiler")

target_include_directories(rexglue PRIVATE ${REXGLUE_ROOT}/src ${REXGLUE_ROOT}/thirdparty/disasm)
target_include_directories(rexglue SYSTEM PRIVATE ${REXGLUE_ROOT}/thirdparty/cli11/include)

target_link_libraries(rexglue PRIVATE rexcodegen rexxenos tomlplusplus zstd-compress smolv)

rex_target_pch(rexglue <CLI/CLI.hpp>)

# The tool runs at build time. An Android build cannot run its own tool, and it builds a second one
# for the build machine.
if (CMAKE_CROSSCOMPILING AND ANDROID)
  include(${REXGLUE_ROOT}/cmake/rexglue_host_tool.cmake)
  rexglue_add_host_tool()
else ()
  add_executable(rex::rexglue ALIAS rexglue)
endif ()
add_dependencies(
  rexglue
  rexfilesystem
  rexapu
  rexhid
  rexui
  rexgpu
  rexxam
  rexxbdm
)
