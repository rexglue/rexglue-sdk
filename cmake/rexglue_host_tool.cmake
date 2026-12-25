# rexglue_host_tool.cmake
#   rexglue_add_host_tool() - the rexglue tool for the build machine in a cross build
include_guard(GLOBAL)

# Sets out_var to the configure preset of the SDK that builds for the build machine, such as
# linux-amd64. The preset name equals the REX_PLATFORM of that build.
function (_rexglue_host_preset out_var)
  if (CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
    set(system linux)
  elseif (CMAKE_HOST_SYSTEM_NAME STREQUAL "Windows")
    set(system win)
  elseif (CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
    set(system mac)
  else ()
    message(FATAL_ERROR "The rexglue tool cannot be built on ${CMAKE_HOST_SYSTEM_NAME}")
  endif ()
  if (CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    set(arch amd64)
  elseif (CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(arch arm64)
  else ()
    message(FATAL_ERROR "The rexglue tool cannot be built on ${CMAKE_HOST_SYSTEM_PROCESSOR}")
  endif ()
  set(${out_var}
      "${system}-${arch}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_add_host_tool()
# Adds the target rexglue-host, part of the default target, which configures and builds this source
# tree with the configure preset of the build machine in <SDK build folder>/rexglue-host. It builds
# the target rexglue in the Release configuration with no tests and with the compiler launchers of
# this build. It links with the install run path, which finds the libraries in the folder of the
# tool there and after the install copies them. The configure runs once, and the build runs on every
# build of rexglue-host, where Ninja of the nested build decides what to rebuild. The tool and the
# shared libraries it loads are written to out/<preset>/Release of the source tree, like a build of
# that preset.
#
# Defines rex::rexglue as an imported executable at the tool.
function (rexglue_add_host_tool)
  _rexglue_host_preset(preset)
  set(build "${PROJECT_BINARY_DIR}/rexglue-host")
  set(dir "${REXGLUE_ROOT}/out/${preset}/Release")
  if (CMAKE_HOST_WIN32)
    set(tool "${dir}/rexglue.exe")
  else ()
    set(tool "${dir}/rexglue")
  endif ()

  set(arguments
      -S
      "${REXGLUE_ROOT}"
      -B
      "${build}"
      --preset
      ${preset}
      -DREXGLUE_BUILD_TESTS=OFF
      -DCMAKE_BUILD_WITH_INSTALL_RPATH=ON
  )
  foreach (language IN ITEMS C CXX)
    if (CMAKE_${language}_COMPILER_LAUNCHER)
      set(launcher "${CMAKE_${language}_COMPILER_LAUNCHER}")
      list(APPEND arguments "-DCMAKE_${language}_COMPILER_LAUNCHER=${launcher}")
    endif ()
  endforeach ()
  add_custom_command(
    OUTPUT "${build}/CMakeCache.txt"
    COMMAND ${CMAKE_COMMAND} ${arguments}
    WORKING_DIRECTORY "${REXGLUE_ROOT}"
    COMMENT "Configuring the rexglue tool for the build machine (${preset})"
    VERBATIM
  )
  add_custom_target(
    rexglue-host ALL
    COMMAND ${CMAKE_COMMAND} --build "${build}" --config Release --target rexglue
    DEPENDS "${build}/CMakeCache.txt"
    BYPRODUCTS "${tool}"
    COMMENT "Building the rexglue tool for the build machine (${preset})"
    USES_TERMINAL VERBATIM
  )

  add_executable(rex::rexglue IMPORTED GLOBAL)
  set_target_properties(rex::rexglue PROPERTIES IMPORTED_LOCATION "${tool}")
endfunction ()
