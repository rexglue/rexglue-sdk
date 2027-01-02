# rexglue_target.cmake
#   rexglue_apply_target_settings(<target>)  - common compile/platform flags
#   rexglue_configure_target(<target> [NO_COPY] [LIBRARY_FOLDER <name>] [EXCLUDE <name>...]
#                            REQUIRED_MODULES <module>... [SUPPORTED_DRIVERS <module>...]
#                            [ON_DEMAND_MODULES <module>...])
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

# Sets out_var to the module name of the module target, and fails configure with prefix when the
# target is no module.
function (_rexglue_get_module_name out_var module prefix)
  set(name "")
  if (TARGET "${module}")
    get_target_property(name "${module}" REXGLUE_MODULE_NAME)
  endif ()
  if (NOT name)
    message(FATAL_ERROR "${prefix}: '${module}' is not a module. A module is an SDK target such "
                        "as rex::gpu, or a name that rexglue_add_module added before this call"
    )
  endif ()
  set(${out_var}
      "${name}"
      PARENT_SCOPE
  )
endfunction ()

# Sets out_var to ON when the module runs on the system the build targets.
function (_rexglue_module_supports_platform out_var module)
  get_target_property(platforms ${module} REXGLUE_MODULE_PLATFORMS)
  if (platforms AND NOT CMAKE_SYSTEM_NAME IN_LIST platforms)
    set(${out_var}
        OFF
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        ON
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# Writes <target>_modules.cpp in the current binary folder, which defines the module list of the
# program from the module targets after target_name, in the order of the arguments, and adds it to
# the target. A file with the same content keeps its time.
function (_rexglue_write_module_list target_name)
  set(declarations "")
  set(rows "")
  foreach (module IN LISTS ARGN)
    get_target_property(name ${module} REXGLUE_MODULE_NAME)
    set(row ".name = ModuleName{\"${name}\"}")
    get_target_property(required ${target_name} REXGLUE_REQUIRED_MODULE_NAMES)
    get_target_property(on_demand ${target_name} REXGLUE_ON_DEMAND_MODULE_NAMES)
    if (name IN_LIST required)
      string(APPEND row ", .is_required = true")
    endif ()
    if (name IN_LIST on_demand)
      string(APPEND row ", .is_on_demand = true")
    endif ()
    get_target_property(keep_on_reload ${module} REXGLUE_MODULE_KEEP_ON_RELOAD)
    if (keep_on_reload)
      string(APPEND row ", .keep_on_reload = true")
    endif ()
    get_target_property(compiled_in ${module} REXGLUE_MODULE_COMPILED_IN)
    if (compiled_in)
      string(MAKE_C_IDENTIFIER "${name}" id)
      string(APPEND declarations "extern \"C\" rex::IModule* ReXGetModule_${id}();\n")
      string(APPEND row ", .compiled_in = ReXGetModule_${id}()")
    endif ()
    string(APPEND rows "      {${row}},\n")
  endforeach ()

  set(source "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_modules.cpp")
  string(
    CONCAT content
           "#include <rex/app/app.h>\n"
           "\n"
           "${declarations}"
           "\n"
           "namespace rex::app::detail {\n"
           "\n"
           "std::span<const DeclaredModule> GetDeclaredModules() {\n"
           "  static const DeclaredModule kModules[] = {\n"
           "${rows}"
           "  };\n"
           "  return kModules;\n"
           "}\n"
           "\n"
           "}  // namespace rex::app::detail\n"
  )
  set(current "")
  if (EXISTS "${source}")
    file(READ "${source}" current)
  endif ()
  if (NOT current STREQUAL content)
    file(WRITE "${source}" "${content}")
  endif ()
  target_sources(${target_name} PRIVATE "${source}")
endfunction ()

# Fails configure when two compiled in modules of modules give the same function name. names has the
# module name of each.
function (_rexglue_check_compiled_in_names prefix modules names)
  set(compiled_in_ids "")
  set(compiled_in_names "")
  foreach (module name IN ZIP_LISTS modules names)
    get_target_property(compiled_in ${module} REXGLUE_MODULE_COMPILED_IN)
    if (NOT compiled_in)
      continue()
    endif ()
    string(MAKE_C_IDENTIFIER "${name}" id)
    if (id IN_LIST compiled_in_ids)
      list(FIND compiled_in_ids "${id}" index)
      list(GET compiled_in_names ${index} first)
      message(FATAL_ERROR "${prefix}: the compiled in modules '${first}' and '${name}' have names "
                          "that differ only in punctuation. Rename one of them"
      )
    endif ()
    list(APPEND compiled_in_ids "${id}")
    list(APPEND compiled_in_names "${name}")
  endforeach ()
endfunction ()

# Fails configure when two modules replace the same one, or when a module is listed with its
# replacement. Sets replaced_names to the names of the replaced modules, and replaced_by_required to
# those that a required module replaces, in the scope of the caller.
function (_rexglue_check_replaced_modules prefix modules names required_names)
  set(replaced_names "")
  set(replacing_names "")
  set(replaced_by_required "")
  foreach (module name IN ZIP_LISTS modules names)
    get_target_property(replaced ${module} REXGLUE_MODULE_REPLACES)
    if (NOT replaced)
      continue()
    endif ()
    if (replaced IN_LIST replaced_names)
      list(FIND replaced_names "${replaced}" index)
      list(GET replacing_names ${index} first)
      message(FATAL_ERROR "${prefix}: '${first}' and '${name}' both replace '${replaced}'")
    endif ()
    if (replaced IN_LIST names)
      message(FATAL_ERROR "${prefix}: '${name}' replaces '${replaced}', and both are listed")
    endif ()
    list(APPEND replaced_names "${replaced}")
    list(APPEND replacing_names "${name}")
    if (name IN_LIST required_names)
      list(APPEND replaced_by_required "${replaced}")
    endif ()
  endforeach ()
  set(replaced_names
      "${replaced_names}"
      PARENT_SCOPE
  )
  set(replaced_by_required
      "${replaced_by_required}"
      PARENT_SCOPE
  )
endfunction ()

# Fails configure when a module requires one that is neither in names nor in replaced_names, or
# stays loaded across a reload and is not in required_names.
function (_rexglue_check_module_requirements prefix modules names replaced_names required_names)
  foreach (module name IN ZIP_LISTS modules names)
    get_target_property(required_modules ${module} REXGLUE_MODULE_REQUIRES)
    if (required_modules)
      foreach (required IN LISTS required_modules)
        if (NOT required IN_LIST names AND NOT required IN_LIST replaced_names)
          message(FATAL_ERROR "${prefix}: '${name}' requires '${required}', which is neither "
                              "listed nor replaced by a listed module"
          )
        endif ()
      endforeach ()
    endif ()
    get_target_property(keep_on_reload ${module} REXGLUE_MODULE_KEEP_ON_RELOAD)
    if (keep_on_reload AND NOT name IN_LIST required_names)
      message(FATAL_ERROR "${prefix}: '${name}' stays loaded across a reload, which requires it "
                          "in REQUIRED_MODULES"
      )
    endif ()
  endforeach ()
endfunction ()

# Fails configure when rexkernel or rexui is in neither list of names.
function (_rexglue_check_title_modules prefix required_names replaced_by_required)
  foreach (title_module IN ITEMS kernel ui)
    if (NOT "rex${title_module}" IN_LIST required_names AND NOT "rex${title_module}" IN_LIST
                                                            replaced_by_required
    )
      message(FATAL_ERROR "${prefix}: a program with a title requires rex::${title_module} or "
                          "its replacement in REQUIRED_MODULES"
      )
    endif ()
  endforeach ()
endfunction ()

# Makes a build of the target build the modules, links the compiled in ones, and sets out_var to the
# others.
function (_rexglue_add_listed_modules out_var target_name modules)
  set(libraries "")
  foreach (module IN LISTS modules)
    get_target_property(real ${module} ALIASED_TARGET)
    if (NOT real)
      set(real ${module})
    endif ()
    get_target_property(imported ${real} IMPORTED)
    if (NOT imported)
      add_dependencies(${target_name} ${real})
    endif ()
    get_target_property(compiled_in ${real} REXGLUE_MODULE_COMPILED_IN)
    if (compiled_in)
      target_link_libraries(${target_name} PRIVATE ${real})
    else ()
      list(APPEND libraries ${module})
    endif ()
  endforeach ()
  set(${out_var}
      "${libraries}"
      PARENT_SCOPE
  )
endfunction ()

# _rexglue_declare_modules(<caller> <target> REQUIRED_MODULES <module>...
#                          [SUPPORTED_DRIVERS <module>...] [ON_DEMAND_MODULES <module>...])
# Checks the module list of a program, then makes a build of the target build the modules, links
# the compiled in ones and writes the module list source. Each error names the caller and the
# target, and every check runs before the target changes. The libraries to copy are listed in the
# REXGLUE_LISTED_MODULES property of the target. For the caller rexglue_setup_target, rex::kernel
# and rex::ui or their replacements are required.
function (_rexglue_declare_modules caller target_name)
  cmake_parse_arguments(
    PARSE_ARGV 2 ARG "" "" "REQUIRED_MODULES;SUPPORTED_DRIVERS;ON_DEMAND_MODULES"
  )
  set(prefix "${caller}: target '${target_name}'")
  if (NOT ARG_REQUIRED_MODULES)
    message(FATAL_ERROR "${prefix}: REQUIRED_MODULES is missing or empty")
  endif ()

  # The modules of other platforms are listed, and left out of everything that follows.
  set(listed_names "")
  set(modules "")
  set(names "")
  set(required_names "")
  set(on_demand_names "")
  foreach (list_name IN ITEMS REQUIRED_MODULES SUPPORTED_DRIVERS ON_DEMAND_MODULES)
    foreach (module IN LISTS ARG_${list_name})
      _rexglue_get_module_name(name "${module}" "${prefix}")
      if (name IN_LIST listed_names)
        message(FATAL_ERROR "${prefix}: '${name}' is listed twice")
      endif ()
      list(APPEND listed_names "${name}")
      _rexglue_module_supports_platform(supported ${module})
      if (NOT supported)
        if (list_name STREQUAL "REQUIRED_MODULES")
          message(FATAL_ERROR "${prefix}: '${name}' is in REQUIRED_MODULES and does not support "
                              "${CMAKE_SYSTEM_NAME}"
          )
        endif ()
        continue()
      endif ()
      list(APPEND modules ${module})
      list(APPEND names "${name}")
      if (list_name STREQUAL "REQUIRED_MODULES")
        list(APPEND required_names "${name}")
      elseif (list_name STREQUAL "ON_DEMAND_MODULES")
        list(APPEND on_demand_names "${name}")
      endif ()
    endforeach ()
  endforeach ()

  _rexglue_check_compiled_in_names("${prefix}" "${modules}" "${names}")
  _rexglue_check_replaced_modules("${prefix}" "${modules}" "${names}" "${required_names}")
  _rexglue_check_module_requirements(
    "${prefix}" "${modules}" "${names}" "${replaced_names}" "${required_names}"
  )
  if (caller STREQUAL "rexglue_setup_target")
    _rexglue_check_title_modules("${prefix}" "${required_names}" "${replaced_by_required}")
  endif ()

  _rexglue_add_listed_modules(libraries ${target_name} "${modules}")
  set_target_properties(
    ${target_name}
    PROPERTIES REXGLUE_LISTED_MODULES "${libraries}"
               REXGLUE_REQUIRED_MODULE_NAMES "${required_names}"
               REXGLUE_ON_DEMAND_MODULE_NAMES "${on_demand_names}"
  )
  _rexglue_write_module_list(${target_name} ${modules})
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

# True in out_var when name is the module name of a module target, or the name of one.
function (_rexglue_is_module out_var name)
  set(candidates "${name}")
  if (name MATCHES "^rex(.+)$")
    list(APPEND candidates "rex::${CMAKE_MATCH_1}")
  endif ()
  set(${out_var}
      OFF
      PARENT_SCOPE
  )
  foreach (candidate IN LISTS candidates)
    if (TARGET "${candidate}")
      get_target_property(module_name "${candidate}" REXGLUE_MODULE_NAME)
      if (module_name)
        set(${out_var}
            ON
            PARENT_SCOPE
        )
      endif ()
    endif ()
  endforeach ()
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
# otherwise. The runtime DLLs leave out the libraries named in dll_excludes. With a LIBRARY_FOLDER
# it ends with the assembly manifest of the folder.
function (_rexglue_add_stage_step target_name dll_excludes)
  _rexglue_get_stage_dir(${target_name} dir)
  set(stage_pdbs "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_stage_pdbs.cmake")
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
              ${manifest_command}
      COMMENT "Copying runtime files for ${target_name}"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  else ()
    add_custom_command(
      TARGET ${target_name}
      POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}" ${ARGN}
      COMMENT "Copying runtime files for ${target_name}"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  endif ()
endfunction ()

# Stages the listed module libraries of the executable. The modules load at runtime and are never
# linked, so TARGET_RUNTIME_DLLS misses them. A module that is a linked SDK library, such as
# rexkernel, is staged with those libraries and not here. On Linux and macOS, rexxam and rexxbdm are
# staged without an entry in the list too, since a program that links rex::sdk links them.
function (_rexglue_stage_modules out_var target_name)
  set(commands ${${out_var}})
  set(linked_names "")
  _rexglue_get_runtime_libs(runtime_libs)
  foreach (runtime_lib IN LISTS runtime_libs)
    get_target_property(name ${runtime_lib} REXGLUE_MODULE_NAME)
    if (name)
      list(APPEND linked_names "${name}")
    endif ()
  endforeach ()
  get_target_property(modules ${target_name} REXGLUE_LISTED_MODULES)
  if (NOT WIN32)
    list(APPEND modules rex::xam rex::xbdm)
  endif ()
  foreach (module IN LISTS modules)
    get_target_property(name ${module} REXGLUE_MODULE_NAME)
    if (NOT name IN_LIST linked_names)
      _rexglue_stage_library(commands ${target_name} ${module})
      list(APPEND linked_names "${name}")
    endif ()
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
# the host links, the listed modules, the shared SDL3 under its staged name, and on Windows the
# assembly manifest of a LIBRARY_FOLDER. Each entry is the absolute path it is staged at, with
# generator expressions where the path depends on the configuration. Call it after
# rexglue_configure_target and use it where generator expressions are accepted, such as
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
    message(
      FATAL_ERROR
        "rexglue_configure_target: '${rejected}' is not accepted. The keywords "
        "are NO_COPY, NO_AGILITY_SDK, LIBRARY_FOLDER <name>, EXCLUDE <name>..., "
        "REQUIRED_MODULES <module>..., SUPPORTED_DRIVERS <module>... and "
        "ON_DEMAND_MODULES <module>..."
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
  set(copy_names rexbase rexppc rexkernel rexapp TracyClient SDL3)
  foreach (excluded_name IN LISTS excluded)
    if (excluded_name IN_LIST copy_names)
      continue()
    endif ()
    _rexglue_is_module(is_module "${excluded_name}")
    if (is_module)
      message(FATAL_ERROR "rexglue_configure_target: '${excluded_name}' is a module. Remove it "
                          "from the module list instead"
      )
    endif ()
    string(REPLACE ";" ", " valid_names "${copy_names}")
    message(FATAL_ERROR "rexglue_configure_target: EXCLUDE name '${excluded_name}' is not "
                        "copied. Valid names: ${valid_names}"
    )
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

# Gives a Windows host the Agility SDK: the D3D12SDKVersion and D3D12SDKPath exports, which make the
# Direct3D 12 runtime load D3D12Core.dll from the D3D12 folder in the folder of the runtime files,
# and that folder with D3D12Core.dll, plus d3d12SDKLayers.dll for Debug. It applies when the module
# list of the host has the Direct3D 12 driver module or the XD3D renderer. With no_copy the exports
# apply, and the host must put the files in the folder itself.
function (_rexglue_add_agility_sdk target_name no_copy)
  set(agility_subdir D3D12)
  get_target_property(library_folder ${target_name} REXGLUE_LIBRARY_FOLDER)
  if (library_folder)
    set(agility_subdir "${library_folder}/D3D12")
  endif ()
  if (NOT WIN32 OR NOT REXGLUE_AGILITY_DIR)
    return()
  endif ()
  set(uses_d3d12 FALSE)
  get_target_property(modules ${target_name} REXGLUE_LISTED_MODULES)
  foreach (module IN LISTS modules)
    get_target_property(name ${module} REXGLUE_MODULE_NAME)
    if (name STREQUAL "rexgpu-xenos-d3d12" OR name STREQUAL "rexgpu-xd3d")
      set(uses_d3d12 TRUE)
    endif ()
  endforeach ()
  if (NOT uses_d3d12)
    return()
  endif ()
  _rexglue_use_agility_sdk(${target_name} "${agility_subdir}" "${no_copy}")
endfunction ()

# Adds the exports of the Agility SDK to a Windows executable that loads it from agility_subdir, a
# folder in the folder of the executable, and without no_copy the files in that folder.
function (_rexglue_use_agility_sdk target_name agility_subdir no_copy)
  string(REPLACE "/" "\\\\" agility_path "${agility_subdir}")
  set(agility_source "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_agility.cpp")
  configure_file(
    "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_agility.cpp.in" "${agility_source}" @ONLY
  )
  target_sources(${target_name} PRIVATE "${agility_source}")
  if (no_copy)
    return()
  endif ()

  set(agility_destination "$<TARGET_FILE_DIR:${target_name}>/${agility_subdir}")
  add_custom_command(
    TARGET ${target_name}
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${agility_destination}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${REXGLUE_AGILITY_DIR}/D3D12Core.dll"
            "$<$<CONFIG:Debug>:${REXGLUE_AGILITY_DIR}/d3d12SDKLayers.dll>" "${agility_destination}"
    COMMENT "Copying the Agility SDK for ${target_name}"
    COMMAND_EXPAND_LISTS VERBATIM
  )
endfunction ()

# rexglue_configure_target(<target> [NO_COPY] [NO_AGILITY_SDK] [LIBRARY_FOLDER <name>]
#                          [EXCLUDE <name>...] REQUIRED_MODULES <module>...
#                          [SUPPORTED_DRIVERS <module>...] [ON_DEMAND_MODULES <module>...])
#   - Host application
# It adds
#   - Build-config define for the version stamp
#   - $ORIGIN RPATH on UNIX so the host finds librexkernel.so next to itself, and in the install
#     layout library folder
#   - The module list of the program, in <target>_modules.cpp
#   - A POST_BUILD copy of the SDK libraries the host links, the listed modules and the shared SDL3
#     into the executable folder. On Windows it also copies TARGET_RUNTIME_DLLS. DLL modules
#     colocate with the host (see rexglue_configure_module_target), so this single copy handles
#     them transitively. A build of the host builds the listed modules.
# Keywords:
#   NO_COPY           Copies nothing. The RPATH, the defines, the allocator, the optimus source
#                     and the Agility SDK exports apply, and a build of the host still builds the
#                     listed modules. On Windows the host then puts D3D12Core.dll in its D3D12
#                     folder itself.
#   NO_AGILITY_SDK    Leaves out the Agility SDK exports and the D3D12 folder, for a host that
#                     manages the Agility SDK itself. The host then uses the system runtime of
#                     Direct3D 12 unless it exports D3D12SDKVersion and D3D12SDKPath on its own.
#   LIBRARY_FOLDER <name>
#                     Copies to the folder <name> in the executable folder, and makes the executable
#                     load its libraries from there. The DLL modules of the title go there too. An
#                     APK has one library folder, so Android ignores it. NO_COPY with LIBRARY_FOLDER
#                     is an error.
#   EXCLUDE <name>... Skips the named items. A name is a linked SDK library (rexbase, rexppc,
#                     rexkernel, rexapp, TracyClient) or SDL3. A module is left out of the module
#                     list instead. NO_COPY with EXCLUDE is an error.
#   REQUIRED_MODULES <module>...
#                     Modules that start with the program. A missing one fails the start. The list
#                     is required.
#   SUPPORTED_DRIVERS <module>...
#                     Modules that a system starts when they serve its driver interface, in list
#                     order.
#   ON_DEMAND_MODULES <module>...
#                     Modules that are copied and start only by name.
# A <module> is a module target, such as rex::gpu, or a name that rexglue_add_module added before
# this call. A driver or a module on demand that does not support the platform is left out.
function (rexglue_configure_target target_name)
  _rexglue_configure_target(rexglue_configure_target ${target_name} ${ARGN})
endfunction ()

# The body of rexglue_configure_target. caller is the command the project called.
function (_rexglue_configure_target caller target_name)
  cmake_parse_arguments(
    PARSE_ARGV 2 ARG "NO_COPY;NO_AGILITY_SDK" "LIBRARY_FOLDER"
    "EXCLUDE;REQUIRED_MODULES;SUPPORTED_DRIVERS;ON_DEMAND_MODULES"
  )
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
  _rexglue_declare_modules(
    ${caller}
    ${target_name}
    REQUIRED_MODULES
    ${ARG_REQUIRED_MODULES}
    SUPPORTED_DRIVERS
    ${ARG_SUPPORTED_DRIVERS}
    ON_DEMAND_MODULES
    ${ARG_ON_DEMAND_MODULES}
  )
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

  if (NOT ARG_NO_AGILITY_SDK)
    _rexglue_add_agility_sdk(${target_name} "${ARG_NO_COPY}")
  endif ()

  if (NOT ARG_NO_COPY)
    _rexglue_stage_runtime_files(${target_name} ${ARG_EXCLUDE})
  endif ()
endfunction ()
