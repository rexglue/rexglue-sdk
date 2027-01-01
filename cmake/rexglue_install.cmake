# SDK Install/Export Rules
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_target.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_module.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_metadata.cmake)

# A file that a project reads gets the time of the install when its content changes, and keeps its
# time otherwise. These are the headers, the package files and the libraries and tools the project
# links, stages or runs. Debug symbol files and licenses are left out. The SDL3 library installs
# after these rules and is left out too.
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_install_times.cmake)
set(_timed_replace ${CMAKE_INSTALL_INCLUDEDIR}/rex)
set(_timed_keep
    ${CMAKE_INSTALL_INCLUDEDIR}/simde
    ${CMAKE_INSTALL_INCLUDEDIR}/imgui.h
    ${CMAKE_INSTALL_INCLUDEDIR}/imconfig.h
    ${CMAKE_INSTALL_INCLUDEDIR}/imgui_internal.h
    ${CMAKE_INSTALL_INCLUDEDIR}/imstb_rectpack.h
    ${CMAKE_INSTALL_INCLUDEDIR}/imstb_textedit.h
    ${CMAKE_INSTALL_INCLUDEDIR}/imstb_truetype.h
    ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)
# An Android package holds the rexglue tool of the build machine in host/bin, with the shared
# libraries it loads, and no rexglue for Android.
set(_timed_targets ${REXGLUE_INSTALL_TARGETS} ${REXGLUE_MODULE_TARGETS})
if (TARGET rexglue-host)
  set(_tool_dir host/bin)
  list(APPEND _timed_keep ${_tool_dir})
else ()
  set(_tool_dir ${CMAKE_INSTALL_BINDIR})
  list(APPEND _timed_targets rexglue)
endif ()
foreach (_timed_target IN LISTS _timed_targets)
  get_target_property(_timed_type ${_timed_target} TYPE)
  if (_timed_type STREQUAL "EXECUTABLE")
    list(APPEND _timed_keep ${CMAKE_INSTALL_BINDIR}/$<TARGET_FILE_NAME:${_timed_target}>)
  elseif (_timed_type STREQUAL "STATIC_LIBRARY")
    list(APPEND _timed_keep ${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:${_timed_target}>)
  elseif (_timed_type STREQUAL "MODULE_LIBRARY" OR _timed_type STREQUAL "SHARED_LIBRARY")
    if (WIN32)
      list(APPEND _timed_keep ${CMAKE_INSTALL_BINDIR}/$<TARGET_FILE_NAME:${_timed_target}>)
      if (_timed_type STREQUAL "SHARED_LIBRARY")
        list(APPEND _timed_keep ${CMAKE_INSTALL_LIBDIR}/$<TARGET_LINKER_FILE_NAME:${_timed_target}>)
      endif ()
    else ()
      list(APPEND _timed_keep ${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:${_timed_target}>)
      if (_timed_type STREQUAL "SHARED_LIBRARY")
        list(APPEND _timed_keep ${CMAKE_INSTALL_LIBDIR}/$<TARGET_SONAME_FILE_NAME:${_timed_target}>)
      endif ()
    endif ()
  endif ()
endforeach ()
rexglue_install_times_begin(REPLACE ${_timed_replace} KEEP ${_timed_keep})

set(_header_set_targets "")
set(_plain_targets "")
foreach (_install_target IN LISTS REXGLUE_INSTALL_TARGETS)
  get_target_property(_header_sets ${_install_target} INTERFACE_HEADER_SETS)
  if (_header_sets)
    list(APPEND _header_set_targets ${_install_target})
  else ()
    list(APPEND _plain_targets ${_install_target})
  endif ()
endforeach ()

set(_header_set_install FILE_SET HEADERS DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(
  TARGETS ${_header_set_targets}
  EXPORT rexglueTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} ${_header_set_install}
)
install(
  TARGETS ${_plain_targets}
  EXPORT rexglueTargets
  ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
  LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

if (WIN32)
  foreach (_install_target IN LISTS REXGLUE_INSTALL_TARGETS)
    get_target_property(_install_type ${_install_target} TYPE)
    if (_install_type STREQUAL "SHARED_LIBRARY" OR _install_type STREQUAL "MODULE_LIBRARY")
      install(
        FILES $<TARGET_PDB_FILE:${_install_target}>
        DESTINATION ${CMAKE_INSTALL_BINDIR}
        CONFIGURATIONS Debug RelWithDebInfo
        OPTIONAL
      )
    endif ()
  endforeach ()
  # SDL installs its PDB file only when Clang has the command line of MSVC.
  install(
    FILES $<TARGET_PDB_FILE:SDL3-shared>
    DESTINATION ${CMAKE_INSTALL_BINDIR}
    CONFIGURATIONS Debug RelWithDebInfo
    OPTIONAL
  )
endif ()

set(REXGLUE_RUNTIME_FILE_TARGETS ${REXGLUE_MODULE_TARGETS})
set(REXGLUE_IMPORTED_MODULES "")
set(REXGLUE_MODULES_CONTENT "")
string(ASCII 10 _nl)
# Windows keeps DLLs in bin. Linux and macOS keep shared libraries in lib.
if (WIN32)
  set(_module_dir ${CMAKE_INSTALL_BINDIR})
else ()
  set(_module_dir ${CMAKE_INSTALL_LIBDIR})
endif ()
set(_config_upper "$<UPPER_CASE:$<CONFIG>>")
foreach (_module IN LISTS REXGLUE_RUNTIME_FILE_TARGETS)
  get_target_property(_export_name ${_module} EXPORT_NAME)
  set(_imported rex::${_export_name})
  list(APPEND REXGLUE_IMPORTED_MODULES ${_imported})

  if (WIN32)
    install(FILES $<TARGET_FILE:${_module}> DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(
      FILES $<TARGET_PDB_FILE:${_module}>
      DESTINATION ${CMAKE_INSTALL_BINDIR}
      CONFIGURATIONS Debug RelWithDebInfo
      OPTIONAL
    )
  else ()
    install(TARGETS ${_module} LIBRARY DESTINATION ${_module_dir} NAMELINK_SKIP)
  endif ()

  set(_set "  set_property(TARGET ${_imported}")
  set(_location "\${PACKAGE_PREFIX_DIR}/${_module_dir}/$<TARGET_FILE_NAME:${_module}>")
  set(_soname "$<TARGET_SONAME_FILE_NAME:${_module}>")
  string(APPEND REXGLUE_MODULES_CONTENT
         "if (\"${_imported}\" IN_LIST _rexglue_created_targets)${_nl}"
  )
  string(APPEND REXGLUE_MODULES_CONTENT "${_set} APPEND PROPERTY IMPORTED_CONFIGURATIONS ")
  string(APPEND REXGLUE_MODULES_CONTENT "${_config_upper})${_nl}")
  string(APPEND REXGLUE_MODULES_CONTENT "${_set} PROPERTY IMPORTED_LOCATION_${_config_upper} ")
  string(APPEND REXGLUE_MODULES_CONTENT "\"${_location}\")${_nl}")
  if (NOT WIN32 AND NOT APPLE)
    string(APPEND REXGLUE_MODULES_CONTENT "${_set} PROPERTY IMPORTED_SONAME_${_config_upper} ")
    string(APPEND REXGLUE_MODULES_CONTENT "\"${_soname}\")${_nl}")
  endif ()
  string(APPEND REXGLUE_MODULES_CONTENT "endif ()${_nl}")
endforeach ()

file(
  GENERATE
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/rexglueModules-$<CONFIG>.cmake
  CONTENT "${REXGLUE_MODULES_CONTENT}"
)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/rexglueModules-$<CONFIG>.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)

# A Debug codegen tool runs an order of magnitude slower and is not installed.
if (TARGET rexglue-host)
  get_target_property(_host_tool rex::rexglue IMPORTED_LOCATION)
  get_filename_component(_host_tool_dir "${_host_tool}" DIRECTORY)
  get_filename_component(_host_tool_name "${_host_tool}" NAME)
  install(PROGRAMS "${_host_tool}" DESTINATION ${_tool_dir})
  # A build for the build machine from the same source tree writes its libraries and test libraries
  # to the folder of the tool too. Only the modules the tool loads at run time and the shared
  # libraries that the tool and those modules link from that folder are installed. The modules are
  # those of the module list in src/rexglue/CMakeLists.txt, which are dependencies of rexglue. The
  # libraries of the build machine system are left out.
  if (CMAKE_HOST_WIN32)
    set(_host_prefix "")
    set(_host_suffix .dll)
  elseif (CMAKE_HOST_APPLE)
    set(_host_prefix lib)
    set(_host_suffix .dylib)
  else ()
    set(_host_prefix lib)
    set(_host_suffix .so)
  endif ()
  get_target_property(_host_module_names rexglue MANUALLY_ADDED_DEPENDENCIES)
  set(_host_modules "")
  foreach (_host_module_name IN LISTS _host_module_names)
    list(APPEND _host_modules
         "${_host_tool_dir}/${_host_prefix}${_host_module_name}${_host_suffix}"
    )
  endforeach ()
  string(
    CONFIGURE
      [[
set(_rexglue_modules "@_host_modules@")
file(
  GET_RUNTIME_DEPENDENCIES
  EXECUTABLES "@_host_tool@"
  MODULES ${_rexglue_modules}
  DIRECTORIES "@_host_tool_dir@"
  RESOLVED_DEPENDENCIES_VAR _rexglue_resolved
  UNRESOLVED_DEPENDENCIES_VAR _rexglue_unresolved
)
file(REAL_PATH "@_host_tool_dir@" _rexglue_host_tool_dir)
set(_rexglue_host_libraries ${_rexglue_modules})
foreach (_rexglue_library IN LISTS _rexglue_resolved)
  file(REAL_PATH "${_rexglue_library}" _rexglue_real)
  cmake_path(GET _rexglue_real PARENT_PATH _rexglue_parent)
  if (_rexglue_parent STREQUAL _rexglue_host_tool_dir)
    list(APPEND _rexglue_host_libraries "${_rexglue_library}")
  endif ()
endforeach ()
list(REMOVE_DUPLICATES _rexglue_host_libraries)
file(
  INSTALL
  DESTINATION "${CMAKE_INSTALL_PREFIX}/@_tool_dir@"
  TYPE SHARED_LIBRARY
  FILES ${_rexglue_host_libraries}
)
]]
      _host_install_code
    @ONLY
  )
  install(CODE "${_host_install_code}")
else ()
  install(
    TARGETS rexglue
    EXPORT rexglueTargets
    RUNTIME DESTINATION ${_tool_dir} CONFIGURATIONS Release RelWithDebInfo
  )
endif ()
# The tool includes the GNU binutils PowerPC disassembler and is distributed under GPL 2.0 or later.
install(
  FILES docs/licenses/disasm/COPYING
  DESTINATION ${_tool_dir}
  RENAME rexglue-COPYING.txt
)
install(
  FILES src/rexglue/NOTICE
  DESTINATION ${_tool_dir}
  RENAME rexglue-NOTICE.txt
)

# Install public headers
install(DIRECTORY include/rex DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# Install generated version header
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/include/rex/version.h
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/rex
)

# Install vendored header-only library headers
install(
  DIRECTORY thirdparty/simde/simde
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
  FILES_MATCHING
  PATTERN "*.h"
)
install(FILES thirdparty/imgui/imgui.h thirdparty/imgui/imconfig.h thirdparty/imgui/imgui_internal.h
              thirdparty/imgui/imstb_rectpack.h thirdparty/imgui/imstb_textedit.h
              thirdparty/imgui/imstb_truetype.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
)

# The license files of what the install includes, as the page appendix/third-party.md lists them.
set(_licenses licenses)
install(FILES thirdparty/libmspack/libmspack/COPYING.LIB DESTINATION ${_licenses}/libmspack)
install(FILES thirdparty/glslang/LICENSE.txt DESTINATION ${_licenses}/glslang)
install(FILES thirdparty/FFmpeg/COPYING.LGPLv2.1 thirdparty/FFmpeg/LICENSE.md
        DESTINATION ${_licenses}/FFmpeg
)
install(FILES thirdparty/tomlplusplus/LICENSE DESTINATION ${_licenses}/tomlplusplus)
install(FILES thirdparty/simde/COPYING DESTINATION ${_licenses}/simde)
install(FILES thirdparty/xxHash/LICENSE DESTINATION ${_licenses}/xxHash)
install(FILES thirdparty/imgui/LICENSE.txt DESTINATION ${_licenses}/imgui)
install(FILES thirdparty/cli11/LICENSE DESTINATION ${_licenses}/cli11)
install(FILES thirdparty/sdl3/LICENSE.txt DESTINATION ${_licenses}/SDL3)
install(FILES thirdparty/zstd/LICENSE DESTINATION ${_licenses}/zstd)
install(FILES thirdparty/smol-v/license.txt DESTINATION ${_licenses}/smol-v)
if (NOT WIN32 OR MINGW)
  # SDL installs a second copy of its license under the data folder here. The copy above is the
  # one the install keeps.
  install(
    CODE "
    set(_sdl_copy \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATAROOTDIR}/licenses\")
    file(REMOVE_RECURSE \"\${_sdl_copy}/SDL3\")
    file(GLOB _sdl_left \"\${_sdl_copy}/*\")
    if (NOT _sdl_left)
      file(REMOVE_RECURSE \"\${_sdl_copy}\")
    endif ()
    get_filename_component(_sdl_data \"\${_sdl_copy}\" DIRECTORY)
    file(GLOB _sdl_left \"\${_sdl_data}/*\")
    if (NOT _sdl_left)
      file(REMOVE_RECURSE \"\${_sdl_data}\")
    endif ()
    "
  )
endif ()
install(FILES thirdparty/inja/LICENSE DESTINATION ${_licenses}/inja)
install(FILES thirdparty/excrypt/LICENSE DESTINATION ${_licenses}/excrypt)
install(FILES thirdparty/spdlog/LICENSE DESTINATION ${_licenses}/spdlog)
install(FILES thirdparty/NRI/LICENSE.txt DESTINATION ${_licenses}/NRI)
install(FILES thirdparty/VulkanMemoryAllocator/LICENSE.txt
        DESTINATION ${_licenses}/VulkanMemoryAllocator
)
install(FILES thirdparty/Vulkan-Headers/LICENSE.md thirdparty/Vulkan-Headers/LICENSES/Apache-2.0.txt
              thirdparty/Vulkan-Headers/LICENSES/MIT.txt DESTINATION ${_licenses}/Vulkan-Headers
)
install(FILES thirdparty/D3D12MemoryAllocator/LICENSE.txt
              thirdparty/D3D12MemoryAllocator/NOTICES.txt
        DESTINATION ${_licenses}/D3D12MemoryAllocator
)
install(FILES docs/licenses/disasm/COPYING DESTINATION ${_licenses}/disasm)
if (REXGLUE_ENABLE_TRACY)
  install(FILES thirdparty/tracy/LICENSE DESTINATION ${_licenses}/tracy)
endif ()
if (WIN32 AND REXGLUE_AGILITY_DIR)
  install(FILES ${REXGLUE_AGILITY_LICENSE} DESTINATION ${_licenses}/AgilitySDK)
endif ()
install(FILES LICENSE DESTINATION ${_licenses})
install(FILES thirdparty/inja/third_party/include/nlohmann/LICENSE.MIT
        DESTINATION ${_licenses}/nlohmann-json
)
install(FILES docs/licenses/tlsf/LICENSE DESTINATION ${_licenses}/tlsf)
install(FILES docs/licenses/renderdoc/LICENSE DESTINATION ${_licenses}/renderdoc)
install(FILES docs/licenses/stb/LICENSE DESTINATION ${_licenses}/stb)
install(FILES docs/licenses/ProggyFonts/LICENSE DESTINATION ${_licenses}/ProggyFonts)
install(FILES docs/licenses/XenonRecomp/LICENSE DESTINATION ${_licenses}/XenonRecomp)
install(FILES docs/licenses/XenosRecomp/LICENSE DESTINATION ${_licenses}/XenosRecomp)
if (REXGLUE_GPU_D3D12)
  install(FILES docs/licenses/dxbc/LICENSE DESTINATION ${_licenses}/dxbc)
  install(FILES docs/licenses/dxc/LICENSE.TXT DESTINATION ${_licenses}/dxc)
  install(FILES docs/licenses/fxaa/LICENSE DESTINATION ${_licenses}/fxaa)
endif ()
if (APPLE)
  install(DIRECTORY docs/licenses/Vulkan-Loader/ DESTINATION ${_licenses}/Vulkan-Loader)
  install(FILES docs/licenses/MoltenVK/LICENSE DESTINATION ${_licenses}/MoltenVK)
endif ()

# Install the NRI public headers. A project includes them as <NRI/NRI.h>, and NRI's own relative
# includes work unchanged under that folder.
install(
  DIRECTORY thirdparty/NRI/Include/
  DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/NRI
  FILES_MATCHING
  PATTERN "*.h"
  PATTERN "NRI.hlsl"
  PATTERN "NRIAgilitySDK.h" EXCLUDE
)

# The Agility SDK runtime files and their license. A Windows project copies the runtime
# files into the D3D12 folder beside its executable, which rexglue_configure_target does.
set(REXGLUE_AGILITY_INSTALL_DIR ${CMAKE_INSTALL_DATADIR}/rexglue/agility)
if (WIN32 AND REXGLUE_AGILITY_DIR)
  install(FILES ${REXGLUE_AGILITY_DIR}/D3D12Core.dll ${REXGLUE_AGILITY_DIR}/d3d12SDKLayers.dll
                ${REXGLUE_AGILITY_LICENSE} DESTINATION ${REXGLUE_AGILITY_INSTALL_DIR}
  )
endif ()

if (APPLE)
  get_target_property(_vulkan_loader_path Vulkan::Vulkan IMPORTED_LOCATION)
  get_filename_component(_vulkan_loader_path "${_vulkan_loader_path}" REALPATH)
  install(
    FILES "${_vulkan_loader_path}"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RENAME libvulkan.1.dylib
  )
  install(
    FILES "$<TARGET_FILE:Vulkan::MoltenVK>"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RENAME libMoltenVK.dylib
  )
  install(FILES cmake/MoltenVK_icd.json DESTINATION ${CMAKE_INSTALL_DATADIR}/vulkan/icd.d)
endif ()

# The module properties of the imported module libraries, and the targets that stand in for the
# modules of other platforms, as calls for the package config file.
function (_rexglue_get_module_arguments out_var target_name)
  set(arguments "")
  get_target_property(keep_on_reload ${target_name} REXGLUE_MODULE_KEEP_ON_RELOAD)
  if (keep_on_reload)
    string(APPEND arguments " KEEP_ON_RELOAD")
  endif ()
  get_target_property(replaced ${target_name} REXGLUE_MODULE_REPLACES)
  if (replaced)
    string(APPEND arguments " REPLACES_MODULE ${replaced}")
  endif ()
  foreach (pair "REQUIRES_MODULES|REXGLUE_MODULE_REQUIRES"
                "SUPPORTED_PLATFORMS|REXGLUE_MODULE_PLATFORMS"
  )
    string(REPLACE "|" ";" pair "${pair}")
    list(GET pair 0 keyword)
    list(GET pair 1 property)
    get_target_property(values ${target_name} ${property})
    if (values)
      list(JOIN values " " values)
      string(APPEND arguments " ${keyword} ${values}")
    endif ()
  endforeach ()
  set(${out_var}
      "${arguments}"
      PARENT_SCOPE
  )
endfunction ()

set(REXGLUE_MODULE_DECLARATIONS "")
foreach (_module IN LISTS REXGLUE_MODULE_TARGETS)
  get_target_property(_export_name ${_module} EXPORT_NAME)
  set(_imported rex::${_export_name})
  _rexglue_get_module_arguments(_arguments ${_module})
  string(APPEND REXGLUE_MODULE_DECLARATIONS
         "if (\"${_imported}\" IN_LIST _rexglue_created_targets)${_nl}"
         "  _rexglue_set_module_properties(${_imported}${_arguments})${_nl}" "endif ()${_nl}"
  )
endforeach ()
get_property(_unsupported_modules GLOBAL PROPERTY REXGLUE_UNSUPPORTED_MODULES)
foreach (_module IN LISTS _unsupported_modules)
  _rexglue_get_module_arguments(_arguments ${_module})
  string(APPEND REXGLUE_MODULE_DECLARATIONS "if (NOT TARGET ${_module})${_nl}"
         "  _rexglue_add_unsupported_module(${_module}${_arguments})${_nl}" "endif ()${_nl}"
  )
endforeach ()

# Generate and install package config files
configure_package_config_file(
  cmake/rexglueConfig.cmake.in ${CMAKE_CURRENT_BINARY_DIR}/rexglueConfig.cmake
  INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)

write_basic_package_version_file(
  ${CMAKE_CURRENT_BINARY_DIR}/rexglueConfigVersion.cmake
  VERSION ${REXGLUE_NUMERIC_VERSION}
  COMPATIBILITY SameMajorVersion
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/rexglueConfig.cmake
              ${CMAKE_CURRENT_BINARY_DIR}/rexglueConfigVersion.cmake
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)

install(
  FILES ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_target.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_codegen.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_codegen_check.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_recomp_options.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_module.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_metadata.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_project.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_stdlib.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_library_folder_manifest.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_stage_pdbs.cmake
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_optimus.cpp.in
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_agility.cpp.in
        ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_host_alloc_stub.cpp
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)
if (ANDROID)
  install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_android.cmake
          DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
  )
  install(DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/cmake/android
          DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
  )
endif ()

# Export targets with rex:: namespace
install(
  EXPORT rexglueTargets
  FILE rexglueTargets.cmake
  NAMESPACE rex::
  DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/rexglue
)

rexglue_install_times_end(REPLACE ${_timed_replace} KEEP ${_timed_keep})

# Register in the CMake User Package Registry after install.
# This makes find_package(rexglue) work with no REXSDK env var or CMAKE_PREFIX_PATH.
# Multiple SxS installs coexist. Each prefix gets a unique hash entry.
# Windows keeps it in HKCU\Software\Kitware\CMake\Packages\rexglue (REG_SZ, value name = MD5 hash)
# Unix keeps it in ~/.cmake/packages/rexglue/<hash> (file containing prefix path)
install(
  CODE [[
    # DESTDIR installs stage package payloads and must not register the staging machine.
    if ("$ENV{DESTDIR}" STREQUAL "" AND NOT "$ENV{REXGLUE_SKIP_PACKAGE_REGISTRATION}")
      # A relative prefix, as in cmake --install --prefix ../x, is made absolute against the folder
      # the install runs from. Windows paths are lower cased before hashing to avoid duplicates.
      cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_PREFIX NORMALIZE OUTPUT_VARIABLE _reg_prefix)
      if (CMAKE_HOST_WIN32)
        string(TOLOWER "${_reg_prefix}" _reg_key)
      else ()
        set(_reg_key "${_reg_prefix}")
      endif ()
      string(MD5 _hash "${_reg_key}")

      if (CMAKE_HOST_WIN32)
        # Windows CMake User Package Registry is stored in HKCU (not the filesystem)
        set(_reg_root "HKCU\\Software\\Kitware\\CMake\\Packages\\rexglue")
        execute_process(
          COMMAND reg add "${_reg_root}" /v "${_hash}" /t REG_SZ /d "${_reg_prefix}" /f
          OUTPUT_QUIET ERROR_QUIET
        )
      else ()
        set(_reg_dir "$ENV{HOME}/.cmake/packages/rexglue")
        file(MAKE_DIRECTORY "${_reg_dir}")
        file(WRITE "${_reg_dir}/${_hash}" "${_reg_prefix}")
      endif ()
      message(STATUS "Registered rexglue in CMake user package registry")
      message(STATUS "  -> ${_reg_prefix}")
    endif ()
]]
)
