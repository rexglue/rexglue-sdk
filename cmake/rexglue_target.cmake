# rexglue_target.cmake
#   rexglue_apply_target_settings(<target>)  - common compile/platform flags
#   rexglue_configure_target(<target> [NO_COPY] [LIBRARY_FOLDER <name>] [EXCLUDE <name>...])
#     - host application
#   rexglue_get_runtime_files(<target> <out>) - files staged for the host
include_guard(GLOBAL)

include(${CMAKE_CURRENT_LIST_DIR}/rexglue_codegen.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_recomp_options.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_stdlib.cmake)
include(GNUInstallDirs)

# rexglue_set_rpath(<target> <origin> [<folder>])
# Sets the run path of a target to its own folder and to the library folder of the install
# layout, so a target installed in the bin folder finds the SDK libraries in the lib folder.
# <origin> is $ORIGIN or @executable_path. The library folder is left out when it is the bin
# folder. <folder> is a folder in the folder of the target, which is searched first.
function (rexglue_set_rpath target_name origin)
  include(GNUInstallDirs)
  file(RELATIVE_PATH libdir_from_bindir "${CMAKE_INSTALL_FULL_BINDIR}"
       "${CMAKE_INSTALL_FULL_LIBDIR}"
  )
  set(rpath "${origin}")
  if (ARGN)
    list(PREPEND rpath "${origin}/${ARGV2}")
  endif ()
  if (NOT libdir_from_bindir STREQUAL "")
    list(APPEND rpath "${origin}/${libdir_from_bindir}")
  endif ()
  set_target_properties(
    ${target_name} PROPERTIES INSTALL_RPATH "${rpath}" BUILD_WITH_INSTALL_RPATH ON
  )
endfunction ()

# Sets out_var to the folder the runtime files of the host are staged in, which is the folder of
# the host or the LIBRARY_FOLDER of rexglue_configure_target in it.
function (_rexglue_get_stage_dir target_name out_var)
  set(folder "$<TARGET_PROPERTY:${target_name},REXGLUE_LIBRARY_FOLDER>")
  set(${out_var}
      "$<TARGET_FILE_DIR:${target_name}>$<$<BOOL:${folder}>:/${folder}>"
      PARENT_SCOPE
  )
endfunction ()

# Adds the commands that stage the Vulkan loader and MoltenVK with their ICD file for the host to
# the list named by out_var.
function (_rexglue_stage_macos_vulkan_runtime out_var target_name)
  if (TARGET Vulkan::Vulkan AND TARGET Vulkan::MoltenVK)
    set(vulkan_loader Vulkan::Vulkan)
    set(moltenvk Vulkan::MoltenVK)
    set(moltenvk_icd "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/MoltenVK_icd.json")
  elseif (TARGET rex::vulkan-loader AND TARGET rex::moltenvk)
    set(vulkan_loader rex::vulkan-loader)
    set(moltenvk rex::moltenvk)
    set(moltenvk_icd "${REXGLUE_MOLTENVK_ICD}")
  else ()
    message(FATAL_ERROR "rexglue: macOS Vulkan runtime targets are unavailable")
  endif ()

  _rexglue_get_stage_dir(${target_name} stage_dir)
  set(commands ${${out_var}})
  list(
    APPEND
    commands
    COMMAND
    ${CMAKE_COMMAND}
    -E
    make_directory
    "${stage_dir}/vulkan/lib"
    "${stage_dir}/vulkan/share/vulkan/icd.d"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "$<TARGET_FILE:${vulkan_loader}>"
    "${stage_dir}/vulkan/lib/libvulkan.1.dylib"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "$<TARGET_FILE:${moltenvk}>"
    "${stage_dir}/vulkan/lib/libMoltenVK.dylib"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "${moltenvk_icd}"
    "${stage_dir}/vulkan/share/vulkan/icd.d/MoltenVK_icd.json"
  )
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_uses_lld(<out_var>)
# Sets <out_var> to ON on Linux x86_64, where ReXGlue binaries use the medium code model and link
# with lld. Code stays under 2 GB, far above a recompiled title, and data above the large data
# threshold goes to .ldata and .lbss. The large model is not used because clang then places
# functions in .ltext.* sections, and the unwinder of libgcc 16 finds no FDE for them, so a C++
# throw through such a frame terminates the process.
function (rexglue_uses_lld out_var)
  if (UNIX
      AND NOT APPLE
      AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"
  )
    set(${out_var}
        ON
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        OFF
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# Old name of rexglue_uses_lld, kept for projects that call it.
function (rexglue_uses_large_code_model out_var)
  rexglue_uses_lld(result)
  set(${out_var}
      ${result}
      PARENT_SCOPE
  )
endfunction ()

# rexglue_cpu_flags(<out_var>)
# The CPU floor flags of every ReXGlue binary, the only place they are defined. The SDK applies
# them to its own targets with add_compile_options. Projects that use the SDK get them through
# rexglue_apply_target_settings, since their presets carry no -march.
# Medium code model on Linux x86_64 for linking with large recompiled executables (35MB+). macOS
# uses the small model because the ld64 linker on macOS 15+ rejects text relocations produced by
# the large model, and macOS maps binaries in the low address space so +/-2GB is sufficient.
function (rexglue_cpu_flags out_var)
  set(flags "")
  rexglue_uses_lld(use_lld)
  if (use_lld)
    list(APPEND flags -mcmodel=medium)
  elseif (
    UNIX
    AND NOT APPLE
    AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64"
  )
    list(APPEND flags -march=armv8-a)
  endif ()
  if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    list(APPEND flags -msse4.1)
  endif ()
  set(${out_var}
      "${flags}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_link_flags(<out_var>)
# The link flags of every ReXGlue binary, the only place they are defined. The SDK applies them to
# its own targets with add_link_options, and rexglue_apply_target_settings applies them to the
# targets of projects. Where the medium code model applies, the binaries link with lld, and the
# configure step fails when lld is missing. Clang takes the full path of the linker it found, so
# a versioned install such as ld.lld-20 works without an unversioned ld.lld.
function (rexglue_link_flags out_var)
  set(flags "")
  rexglue_uses_lld(use_lld)
  if (use_lld)
    find_program(REXGLUE_LLD NAMES ld.lld-23 ld.lld-22 ld.lld-21 ld.lld-20 ld.lld)
    if (NOT REXGLUE_LLD)
      message(FATAL_ERROR "ReXGlue links with lld on Linux x86_64. "
                          "Install lld-20 (sudo apt install lld-20) and configure again."
      )
    endif ()
    if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
      list(APPEND flags "--ld-path=${REXGLUE_LLD}")
    else ()
      list(APPEND flags -fuse-ld=lld)
    endif ()
  endif ()
  set(${out_var}
      "${flags}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_apply_target_settings(<target>) - Common flags
# Applied to both host apps and title DLL modules. Compile/link flags only.
# Runtime DLL staging is the host's job (see rexglue_configure_target).
function (rexglue_apply_target_settings target_name)
  rexglue_cpu_flags(flags)
  target_compile_options(${target_name} PRIVATE ${flags})
  rexglue_link_flags(link_flags)
  target_link_options(${target_name} PRIVATE ${link_flags})
  if (UNIX
      AND NOT APPLE
      AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"
  )
    target_link_options(${target_name} PRIVATE -Wl,--no-relax)
  endif ()
endfunction ()

# rexglue_link_host_allocator(<target>)
# Adds the operator new and delete forwarders to an executable or a shared library, so memory
# allocated in one binary can be freed in another. Static libraries are skipped because they link
# into a binary that has the forwarders.
function (rexglue_link_host_allocator target_name)
  get_target_property(target_type ${target_name} TYPE)
  if (target_type STREQUAL "EXECUTABLE"
      OR target_type STREQUAL "SHARED_LIBRARY"
      OR target_type STREQUAL "MODULE_LIBRARY"
  )
    target_sources(
      ${target_name} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_host_alloc_stub.cpp"
    )
  endif ()
endfunction ()

# Adds a file staged for the host to the REXGLUE_RUNTIME_FILES property of the host, as the path
# it is staged at. rexglue_get_runtime_files reads the property.
function (_rexglue_add_runtime_file target_name file_name)
  _rexglue_get_stage_dir(${target_name} stage_dir)
  set_property(
    TARGET ${target_name}
    APPEND
    PROPERTY REXGLUE_RUNTIME_FILES "${stage_dir}/${file_name}"
  )
endfunction ()

# The modules of rexglue_add_module and the hosts of rexglue_configure_target are listed on an
# imported target, which every directory sees.
function (_rexglue_ensure_module_list)
  if (NOT TARGET _rexglue_project_modules)
    add_library(_rexglue_project_modules INTERFACE IMPORTED GLOBAL)
  endif ()
endfunction ()

# Makes a build of the host build the module. A host that copies files also relinks when the module
# changes and lists the copy in its runtime files.
function (_rexglue_add_host_module host_target module_target)
  add_dependencies(${host_target} ${module_target})
  get_target_property(no_copy ${host_target} REXGLUE_NO_COPY)
  if (NOT no_copy)
    set_property(
      TARGET ${host_target}
      APPEND
      PROPERTY LINK_DEPENDS "$<TARGET_FILE:${module_target}>"
    )
    _rexglue_add_runtime_file(${host_target} "$<TARGET_FILE_NAME:${module_target}>")
  endif ()
endfunction ()

# Lists a host and adds the modules declared before it.
function (_rexglue_register_host target_name no_copy)
  _rexglue_ensure_module_list()
  set_target_properties(${target_name} PROPERTIES REXGLUE_NO_COPY "${no_copy}")
  set_property(
    TARGET _rexglue_project_modules
    APPEND
    PROPERTY REXGLUE_HOSTS ${target_name}
  )
  get_property(
    modules
    TARGET _rexglue_project_modules
    PROPERTY REXGLUE_MODULES
  )
  foreach (module_target IN LISTS modules)
    _rexglue_add_host_module(${target_name} ${module_target})
  endforeach ()
endfunction ()

# Lists a module and adds it to the hosts declared before it. The copy commands of those hosts read
# the list when the build files are generated.
function (_rexglue_register_module target_name)
  _rexglue_ensure_module_list()
  set_property(
    TARGET _rexglue_project_modules
    APPEND
    PROPERTY REXGLUE_MODULES ${target_name}
  )
  set_property(
    TARGET _rexglue_project_modules
    APPEND
    PROPERTY REXGLUE_MODULE_FILES "$<TARGET_FILE:${target_name}>"
  )
  get_property(
    hosts
    TARGET _rexglue_project_modules
    PROPERTY REXGLUE_HOSTS
  )
  foreach (host_target IN LISTS hosts)
    _rexglue_add_host_module(${host_target} ${target_name})
  endforeach ()
endfunction ()

# Adds the commands that stage a library for the host to the list named by out_var, and keeps the
# host relinking when it changes.
function (_rexglue_stage_library out_var target_name library)
  _rexglue_add_runtime_file(${target_name} "$<TARGET_FILE_NAME:${library}>")
  _rexglue_get_stage_dir(${target_name} stage_dir)
  set(commands ${${out_var}})
  list(
    APPEND
    commands
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    $<TARGET_FILE:${library}>
    ${stage_dir}
  )
  if (WIN32)
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -DDEST=${stage_dir}
      -P
      ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_stage_pdbs.cmake
      $<TARGET_FILE:${library}>
    )
  endif ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
  set_property(
    TARGET ${target_name}
    APPEND
    PROPERTY LINK_DEPENDS "$<TARGET_FILE:${library}>"
  )
endfunction ()

# Lists the names the EXCLUDE keyword of rexglue_configure_target accepts: the staged provider
# modules, the SDK libraries a host links and SDL3. Names that exist on another platform only are
# included.
function (_rexglue_get_copy_names out_var)
  _rexglue_get_staged_modules(modules aliases)
  set(${out_var}
      "${modules};rexbase;rexppc;rexkernel;rexapp;TracyClient;SDL3"
      PARENT_SCOPE
  )
endfunction ()

# Lists the SDK libraries a host links, the in-tree target or the installed import of each. The
# libraries named after out_var are left out.
function (_rexglue_get_runtime_libs out_var)
  set(excluded ${ARGN})
  set(libs "")
  foreach (pair "rex::base|rexbase" "rex::ppc|rexppc" "rex::kernel|rexkernel" "rex::app|rexapp"
                "rex::TracyClient|TracyClient"
  )
    string(REPLACE "|" ";" candidates "${pair}")
    list(GET candidates -1 pair_name)
    if (pair_name IN_LIST excluded)
      continue()
    endif ()
    foreach (candidate IN LISTS candidates)
      if (TARGET ${candidate})
        list(APPEND libs ${candidate})
        break()
      endif ()
    endforeach ()
  endforeach ()
  set(${out_var}
      "${libs}"
      PARENT_SCOPE
  )
endfunction ()

# macOS and Linux host. $<TARGET_RUNTIME_DLLS> does not resolve imported shared
# libraries, so stage them for the executable (paired with the
# @executable_path or $ORIGIN rpath). SDL3 is staged by _rexglue_stage_sdl. Target names differ
# between an in-tree build and an installed SDK import.
function (_rexglue_stage_unix_runtime out_var target_name)
  set(commands ${${out_var}})
  _rexglue_get_stage_dir(${target_name} stage_dir)
  _rexglue_get_runtime_libs(runtime_libs ${ARGN})
  foreach (runtime_lib IN LISTS runtime_libs)
    _rexglue_add_runtime_file(${target_name} "$<TARGET_FILE_NAME:${runtime_lib}>")
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -E
      copy_if_different
      $<TARGET_FILE:${runtime_lib}>
      ${stage_dir}
    )
  endforeach ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Adds the one POST_BUILD step that stages every runtime file for the host, so the build prints
# a single line for the target. On Windows it starts with the runtime DLLs and their PDBs, and the
# host relinks when a staged DLL changes, since an unchanged import library skips the link
# otherwise. The runtime DLLs leave out the libraries named in dll_excludes. The modules of
# rexglue_add_module follow, a list that is complete only when the build files are generated. With a
# LIBRARY_FOLDER it ends with the assembly manifest of the folder.
function (_rexglue_add_stage_step target_name dll_excludes)
  _rexglue_ensure_module_list()
  _rexglue_get_stage_dir(${target_name} dir)
  set(stage_pdbs "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_stage_pdbs.cmake")
  set(modules "$<GENEX_EVAL:$<TARGET_PROPERTY:_rexglue_project_modules,REXGLUE_MODULE_FILES>>")
  set(copy_modules "$<$<BOOL:${modules}>:${CMAKE_COMMAND};-E;copy_if_different;${modules};${dir}>")
  if (WIN32)
    set(dlls "$<TARGET_RUNTIME_DLLS:${target_name}>")
    foreach (excluded_target IN LISTS dll_excludes)
      set(dlls "$<FILTER:${dlls},EXCLUDE,[/\\\\]$<TARGET_FILE_NAME:${excluded_target}>$>")
    endforeach ()
    set_property(
      TARGET ${target_name}
      APPEND
      PROPERTY LINK_DEPENDS "${dlls}"
    )
    set(manifest_command "")
    get_target_property(library_folder ${target_name} REXGLUE_LIBRARY_FOLDER)
    if (library_folder)
      set(manifest_command
          COMMAND ${CMAKE_COMMAND} "-DFOLDER=${dir}" -P
          "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_library_folder_manifest.cmake"
      )
    endif ()
    add_custom_command(
      TARGET ${target_name}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}"
      COMMAND "$<$<BOOL:${dlls}>:${CMAKE_COMMAND};-E;copy_if_different;${dlls};${dir}>"
      COMMAND "$<$<BOOL:${dlls}>:${CMAKE_COMMAND};-DDEST=${dir};-P;${stage_pdbs};${dlls}>" ${ARGN}
      COMMAND "${copy_modules}"
      COMMAND "$<$<BOOL:${modules}>:${CMAKE_COMMAND};-DDEST=${dir};-P;${stage_pdbs};${modules}>"
              ${manifest_command}
      COMMENT "Copying runtime files for ${target_name}"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  else ()
    add_custom_command(
      TARGET ${target_name}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}" ${ARGN}
      COMMAND "${copy_modules}"
      COMMENT "Copying runtime files for ${target_name}"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  endif ()
endfunction ()

# Sets the two variables to the provider module targets and the installed import of each, in the
# same order.
function (_rexglue_get_staged_modules out_targets out_aliases)
  set(${out_targets}
      rexfilesystem
      rexapu
      rexhid
      rexui
      rexgpu
      rexxam
      rexxbdm
      rexgpu-xenos-null
      rexgpu-xenos-vulkan
      rexgpu-xenos-d3d12
      rexapu-sdl3
      rexhid-sdl3
      rexui-sdl3
      rexhid-xinput
      PARENT_SCOPE
  )
  set(${out_aliases}
      rex::filesystem
      rex::apu
      rex::hid
      rex::ui
      rex::gpu
      rex::xam
      rex::xbdm
      rex::gpu-xenos-null
      rex::gpu-xenos-vulkan
      rex::gpu-xenos-d3d12
      rex::apu-sdl3
      rex::hid-sdl3
      rex::ui-sdl3
      rex::hid-xinput
      PARENT_SCOPE
  )
endfunction ()

# Stages every built provider module for the executable, from the in-tree
# target when it exists and from the installed import otherwise. The modules load
# at runtime and are never linked, so TARGET_RUNTIME_DLLS misses them.
function (_rexglue_stage_modules out_var target_name)
  set(excluded ${ARGN})
  set(commands ${${out_var}})
  _rexglue_get_staged_modules(staged_targets staged_aliases)
  foreach (module imported IN ZIP_LISTS staged_targets staged_aliases)
    if (module IN_LIST excluded OR (NOT WIN32 AND module STREQUAL "rexhid-xinput"))
      continue()
    endif ()
    if (TARGET ${module})
      set(module_target ${module})
      add_dependencies(${target_name} ${module})
    elseif (TARGET ${imported})
      set(module_target ${imported})
    else ()
      continue()
    endif ()
    _rexglue_stage_library(commands ${target_name} ${module_target})
  endforeach ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Stages the shared SDL3 for the executable, where the modules find it. The modules load at
# runtime, so the executable does not link SDL3 and $<TARGET_RUNTIME_DLLS> misses it. On Linux and
# macOS the copy takes the soname, since the modules refer to that name.
function (_rexglue_stage_sdl out_var target_name)
  if (NOT TARGET SDL3::SDL3-shared)
    return()
  endif ()
  set(commands ${${out_var}})
  if (WIN32)
    _rexglue_stage_library(commands ${target_name} SDL3::SDL3-shared)
  else ()
    _rexglue_get_stage_dir(${target_name} stage_dir)
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -E
      copy_if_different
      $<TARGET_FILE:SDL3::SDL3-shared>
      ${stage_dir}/$<TARGET_SONAME_FILE_NAME:SDL3::SDL3-shared>
    )
    set_property(
      TARGET ${target_name}
      APPEND
      PROPERTY LINK_DEPENDS "$<TARGET_FILE:SDL3::SDL3-shared>"
    )
    _rexglue_add_runtime_file(${target_name} "$<TARGET_SONAME_FILE_NAME:SDL3::SDL3-shared>")
  endif ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# rexglue_get_runtime_files(<host_target> <out_var>)
# Sets out_var to the files rexglue_configure_target stages for the host, being the SDK libraries
# the host links, every provider module, the shared SDL3 under its staged name, the modules that
# rexglue_add_module added before this call, and on Windows the assembly manifest of a
# LIBRARY_FOLDER. Each entry is the absolute path it is staged at, with generator expressions where
# the path depends on the configuration. Call it after rexglue_configure_target and use it where
# generator expressions are accepted, such as
# install(FILES) and file(GENERATE).
function (rexglue_get_runtime_files target_name out_var)
  get_target_property(files ${target_name} REXGLUE_RUNTIME_FILES)
  if (NOT files)
    set(files "")
  endif ()
  set(${out_var}
      "${files}"
      PARENT_SCOPE
  )
endfunction ()

# Fails configure when the keywords of rexglue_configure_target are wrong. Takes the unparsed
# arguments, the names with missing values, NO_COPY as a boolean, the LIBRARY_FOLDER and the
# EXCLUDE names in quotes.
function (_rexglue_check_copy_args unparsed missing no_copy library_folder excluded)
  if (unparsed)
    list(GET unparsed 0 rejected)
    message(FATAL_ERROR "rexglue_configure_target: '${rejected}' is not accepted. The keywords "
                        "are NO_COPY, LIBRARY_FOLDER <name> and EXCLUDE <name>..."
    )
  endif ()
  if ("LIBRARY_FOLDER" IN_LIST missing)
    message(FATAL_ERROR "rexglue_configure_target: LIBRARY_FOLDER needs a name")
  endif ()
  if (library_folder AND NOT library_folder MATCHES "^[A-Za-z0-9][A-Za-z0-9_-]*$")
    message(
      FATAL_ERROR
        "rexglue_configure_target: LIBRARY_FOLDER '${library_folder}' is not a "
        "folder name. It starts with a letter or a digit and holds letters, digits, '_' and '-'"
    )
  endif ()
  if (no_copy AND library_folder)
    message(FATAL_ERROR "rexglue_configure_target: NO_COPY copies nothing, so it cannot be "
                        "combined with LIBRARY_FOLDER"
    )
  endif ()
  if ("EXCLUDE" IN_LIST missing)
    message(FATAL_ERROR "rexglue_configure_target: EXCLUDE needs at least one name")
  endif ()
  if (no_copy AND excluded)
    message(FATAL_ERROR "rexglue_configure_target: NO_COPY copies nothing, so it cannot be "
                        "combined with EXCLUDE"
    )
  endif ()
  _rexglue_get_copy_names(copy_names)
  foreach (excluded_name IN LISTS excluded)
    if (NOT excluded_name IN_LIST copy_names)
      string(REPLACE ";" ", " valid_names "${copy_names}")
      message(FATAL_ERROR "rexglue_configure_target: EXCLUDE name '${excluded_name}' is not "
                          "copied. Valid names: ${valid_names}"
      )
    endif ()
  endforeach ()
endfunction ()

# Adds the POST_BUILD step that stages the runtime files of a host, leaving out the EXCLUDE names
# after target_name.
function (_rexglue_stage_runtime_files target_name)
  set(excluded ${ARGN})
  set(stage_commands "")
  if (NOT WIN32)
    _rexglue_stage_unix_runtime(stage_commands ${target_name} ${excluded})
  else ()
    _rexglue_get_runtime_libs(runtime_libs ${excluded})
    foreach (runtime_lib IN LISTS runtime_libs)
      _rexglue_stage_library(stage_commands ${target_name} ${runtime_lib})
    endforeach ()
  endif ()

  _rexglue_stage_modules(stage_commands ${target_name} ${excluded})
  if (NOT "SDL3" IN_LIST excluded)
    _rexglue_stage_sdl(stage_commands ${target_name})
  endif ()

  if (APPLE)
    _rexglue_stage_macos_vulkan_runtime(stage_commands ${target_name})
  endif ()

  _rexglue_get_runtime_libs(dll_excludes)
  _rexglue_get_runtime_libs(kept_libs ${excluded})
  if (kept_libs)
    list(REMOVE_ITEM dll_excludes ${kept_libs})
  endif ()
  _rexglue_add_stage_step(${target_name} "${dll_excludes}" ${stage_commands})
endfunction ()

# Makes a Windows executable load the DLLs it imports from its library folder. The folder is a
# private side-by-side assembly of the same name, which the manifest of the executable depends on
# and the manifest in the folder describes.
function (_rexglue_link_library_folder target_name library_folder)
  string(CONCAT identity "type='win32' name='${library_folder}' version='1.0.0.0' " "language='*'")
  target_link_options(${target_name} PRIVATE "LINKER:/MANIFESTDEPENDENCY:${identity}")
  _rexglue_add_runtime_file(${target_name} "${library_folder}.manifest")
endfunction ()

# rexglue_configure_target(<target> [NO_COPY] [LIBRARY_FOLDER <name>] [EXCLUDE <name>...])
#   - Host application
# It adds
#   - Build-config define for the version stamp
#   - $ORIGIN RPATH on UNIX so the host finds librexkernel.so next to itself, and in the install
#     layout library folder
#   - A POST_BUILD copy of the SDK libraries the host links, every built provider module and the
#     shared SDL3 into the executable folder. On Windows it also copies TARGET_RUNTIME_DLLS.
#     DLL modules colocate with the host (see rexglue_configure_module_target),
#     so this single copy handles them transitively.
#     The copy takes every module of rexglue_add_module, declared before or after this call, and a
#     build of the host builds them.
# Keywords:
#   NO_COPY           Copies nothing. The RPATH, the defines, the allocator and the optimus source
#                     still apply, and a build of the host still builds the modules.
#   LIBRARY_FOLDER <name>
#                     Copies to the folder <name> in the executable folder, and makes the executable
#                     load its libraries from there. The DLL modules of the title go there too. An
#                     APK has one library folder, so Android ignores it. NO_COPY with LIBRARY_FOLDER
#                     is an error.
#   EXCLUDE <name>... Skips the named items. A name is a provider module target (rexfilesystem,
#                     rexapu, rexhid, rexui, rexgpu, rexxam, rexxbdm, rexgpu-xenos-null,
#                     rexgpu-xenos-vulkan, rexgpu-xenos-d3d12, rexapu-sdl3, rexhid-sdl3,
#                     rexui-sdl3, rexhid-xinput), a linked SDK library (rexbase, rexppc,
#                     rexkernel, rexapp, TracyClient) or SDL3. A name of another platform is
#                     accepted and ignored. NO_COPY with EXCLUDE is an error.
function (rexglue_configure_target target_name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "NO_COPY" "LIBRARY_FOLDER" "EXCLUDE")
  rexglue_check_stdlib()
  _rexglue_check_copy_args(
    "${ARG_UNPARSED_ARGUMENTS}" "${ARG_KEYWORDS_MISSING_VALUES}" "${ARG_NO_COPY}"
    "${ARG_LIBRARY_FOLDER}" "${ARG_EXCLUDE}"
  )
  set(library_folder "${ARG_LIBRARY_FOLDER}")
  if (ANDROID)
    set(library_folder "")
  endif ()
  string(TOLOWER "${library_folder}" folder_name)
  string(TOLOWER "${target_name}" executable_name)
  if (folder_name STREQUAL executable_name)
    message(FATAL_ERROR "rexglue_configure_target: LIBRARY_FOLDER '${library_folder}' is the "
                        "name of the executable"
    )
  endif ()
  set_property(TARGET ${target_name} PROPERTY REXGLUE_LIBRARY_FOLDER "${library_folder}")

  target_compile_definitions(${target_name} PRIVATE REXGLUE_BUILD_CONFIG="$<CONFIG>")

  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${target_name} "$ORIGIN" ${library_folder})
  elseif (APPLE)
    # macOS analogue of $ORIGIN to resolve @rpath dylibs (librexkernel,
    # libTracyClient, ...) next to the executable. Pairs with the runtime
    # dylib staging below so the app is self-contained.
    rexglue_set_rpath(${target_name} "@executable_path" ${library_folder})
  endif ()

  rexglue_apply_target_settings(${target_name})
  rexglue_link_host_allocator(${target_name})

  if (WIN32)
    set(optimus_source "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_optimus.cpp")
    configure_file(
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_optimus.cpp.in" "${optimus_source}" COPYONLY
    )
    target_sources(${target_name} PRIVATE "${optimus_source}")
    if (library_folder)
      _rexglue_link_library_folder(${target_name} ${library_folder})
    endif ()
  endif ()

  _rexglue_register_host(${target_name} ${ARG_NO_COPY})

  if (NOT ARG_NO_COPY)
    _rexglue_stage_runtime_files(${target_name} ${ARG_EXCLUDE})
  endif ()
endfunction ()
