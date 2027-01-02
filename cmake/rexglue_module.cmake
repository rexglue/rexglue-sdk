# rexglue_module.cmake
#   rexglue_add_module(<name> ... <source>...) - SDK module library
#   rexglue_configure_module_target(<target> ...) - title DLL module
include_guard(GLOBAL)

include(${CMAKE_CURRENT_LIST_DIR}/rexglue_target.cmake)

# _rexglue_set_module_properties(<target> [KEEP_ON_RELOAD] [REPLACES_MODULE <module>]
#                                [REQUIRES_MODULES <module>...] [SUPPORTED_PLATFORMS <system>...])
# Makes the target a module, whose name is the target name, with "rex::" read as "rex". <module> is
# a module name and <system> a value of CMAKE_SYSTEM_NAME. An exported target takes the properties
# with it.
function (_rexglue_set_module_properties target_name)
  cmake_parse_arguments(
    PARSE_ARGV 1 ARG "KEEP_ON_RELOAD" "REPLACES_MODULE" "REQUIRES_MODULES;SUPPORTED_PLATFORMS"
  )
  if (ARG_UNPARSED_ARGUMENTS OR ARG_KEYWORDS_MISSING_VALUES)
    message(FATAL_ERROR "_rexglue_set_module_properties: ${target_name} has extra or incomplete "
                        "arguments: ${ARG_UNPARSED_ARGUMENTS} ${ARG_KEYWORDS_MISSING_VALUES}"
    )
  endif ()
  string(REGEX REPLACE "^rex::" "rex" name "${target_name}")
  set_property(TARGET ${target_name} PROPERTY REXGLUE_MODULE_NAME "${name}")
  if (ARG_KEEP_ON_RELOAD)
    set_property(TARGET ${target_name} PROPERTY REXGLUE_MODULE_KEEP_ON_RELOAD TRUE)
  endif ()
  if (ARG_REPLACES_MODULE)
    set_property(TARGET ${target_name} PROPERTY REXGLUE_MODULE_REPLACES "${ARG_REPLACES_MODULE}")
  endif ()
  if (ARG_REQUIRES_MODULES)
    set_property(TARGET ${target_name} PROPERTY REXGLUE_MODULE_REQUIRES ${ARG_REQUIRES_MODULES})
  endif ()
  if (ARG_SUPPORTED_PLATFORMS)
    set_property(TARGET ${target_name} PROPERTY REXGLUE_MODULE_PLATFORMS ${ARG_SUPPORTED_PLATFORMS})
  endif ()
  set_property(
    TARGET ${target_name}
    APPEND
    PROPERTY EXPORT_PROPERTIES REXGLUE_MODULE_NAME REXGLUE_MODULE_KEEP_ON_RELOAD
             REXGLUE_MODULE_REPLACES REXGLUE_MODULE_REQUIRES REXGLUE_MODULE_PLATFORMS
  )
endfunction ()

# _rexglue_add_unsupported_module(<target> <arguments of _rexglue_set_module_properties>...)
# Adds a target in place of a module that another platform has, so that a module list can name it.
function (_rexglue_add_unsupported_module target_name)
  add_library(${target_name} INTERFACE IMPORTED GLOBAL)
  _rexglue_set_module_properties(${target_name} ${ARGN})
  set_property(GLOBAL APPEND PROPERTY REXGLUE_UNSUPPORTED_MODULES ${target_name})
endfunction ()

# Sets out_var to the arguments of _rexglue_set_module_properties that the ARG_ variables of
# rexglue_add_module give.
function (_rexglue_get_module_properties out_var)
  set(properties "")
  if (ARG_KEEP_ON_RELOAD)
    list(APPEND properties KEEP_ON_RELOAD)
  endif ()
  if (ARG_REPLACES_MODULE)
    _rexglue_get_module_name(replaced "${ARG_REPLACES_MODULE}" "rexglue_add_module")
    list(APPEND properties REPLACES_MODULE ${replaced})
  endif ()
  if (ARG_REQUIRES_MODULES)
    list(APPEND properties REQUIRES_MODULES)
    foreach (module IN LISTS ARG_REQUIRES_MODULES)
      _rexglue_get_module_name(required "${module}" "rexglue_add_module")
      list(APPEND properties ${required})
    endforeach ()
  endif ()
  if (ARG_SUPPORTED_PLATFORMS)
    list(APPEND properties SUPPORTED_PLATFORMS ${ARG_SUPPORTED_PLATFORMS})
  endif ()
  set(${out_var}
      "${properties}"
      PARENT_SCOPE
  )
endfunction ()

# Adds a module that is built into the program that lists it.
function (_rexglue_add_compiled_in_module name sources properties)
  string(MAKE_C_IDENTIFIER "${name}" identifier)
  add_library(${name} OBJECT ${sources})
  target_link_libraries(${name} PRIVATE rex::sdk)
  rexglue_apply_target_settings(${name})
  set_target_properties(
    ${name}
    PROPERTIES CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON
               POSITION_INDEPENDENT_CODE ON
               REXGLUE_MODULE_COMPILED_IN TRUE
  )
  target_compile_definitions(
    ${name} PRIVATE REX_COMPILED_MODULE=${identifier} REX_MODULE_TARGET_NAME="${name}"
  )
  _rexglue_set_module_properties(${name} ${properties})
endfunction ()

# rexglue_add_module(<name> [COMPILED_IN] [KEEP_ON_RELOAD] [REPLACES_MODULE <module>] <source>...
#                    [REQUIRES_MODULES <module>...] [SUPPORTED_PLATFORMS <system>...])
# Adds the module <name>, which a module list of rexglue_configure_target names to use it. It is a
# shared library under the file name the SDK loads it by. Its sources are compiled with
# REX_MODULE_TARGET_NAME set to <name> as a string literal.
# Keywords:
#   COMPILED_IN      Builds the sources into the program that lists the module, not into a library.
#                    The sources are compiled with REX_COMPILED_MODULE set to the C identifier of
#                    <name>.
#   KEEP_ON_RELOAD   The module stays loaded and started across a reload. Only a required module of
#                    a program can do that.
#   REPLACES_MODULE <module>
#                    A target such as rex::apu, whose place the module takes.
#   REQUIRES_MODULES <module>...
#                    Targets such as rex::apu, which a list with this module includes.
#   SUPPORTED_PLATFORMS <system>...
#                    Values of CMAKE_SYSTEM_NAME. On another system nothing is built, and a list
#                    leaves the module out.
function (rexglue_add_module)
  if (ARGC EQUAL 0)
    message(FATAL_ERROR "rexglue_add_module: expected rexglue_add_module(<name> <source>...)")
  endif ()
  set(name "${ARGV0}")
  string(LENGTH "${name}" name_length)
  if (NOT name MATCHES "^[A-Za-z0-9_.-]+$"
      OR name_length GREATER 63
      OR name STREQUAL "."
      OR name STREQUAL ".."
  )
    message(FATAL_ERROR "rexglue_add_module: '${name}' is not a module name. A name has 1 to 63 "
                        "ASCII letters, digits, '-', '_' and '.', and is neither '.' nor '..'"
    )
  endif ()
  cmake_parse_arguments(
    PARSE_ARGV 1 ARG "COMPILED_IN;KEEP_ON_RELOAD" "REPLACES_MODULE"
    "REQUIRES_MODULES;SUPPORTED_PLATFORMS"
  )
  if (ARG_KEYWORDS_MISSING_VALUES)
    list(GET ARG_KEYWORDS_MISSING_VALUES 0 keyword)
    message(FATAL_ERROR "rexglue_add_module: module '${name}' has ${keyword} with no value")
  endif ()
  set(sources ${ARG_UNPARSED_ARGUMENTS})
  if (NOT sources)
    message(FATAL_ERROR "rexglue_add_module: module '${name}' has no sources")
  endif ()

  _rexglue_get_module_properties(properties)
  if (ARG_SUPPORTED_PLATFORMS AND NOT CMAKE_SYSTEM_NAME IN_LIST ARG_SUPPORTED_PLATFORMS)
    _rexglue_add_unsupported_module(${name} ${properties})
    return()
  endif ()

  if (ARG_COMPILED_IN)
    _rexglue_add_compiled_in_module(${name} "${sources}" "${properties}")
    return()
  endif ()

  add_library(${name} SHARED ${sources})
  target_link_libraries(${name} PRIVATE rex::sdk)
  target_compile_definitions(${name} PRIVATE REX_MODULE_TARGET_NAME="${name}")
  rexglue_apply_target_settings(${name})
  rexglue_link_host_allocator(${name})
  set_target_properties(
    ${name} PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON
  )
  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${name} "$ORIGIN")
  elseif (APPLE)
    rexglue_set_rpath(${name} "@executable_path")
  endif ()

  # The loader adds the postfix of the configuration of rexbase to the module name. The
  # configuration of the project can map to another one, so the file name of rexbase decides.
  set(base_file "$<TARGET_FILE_NAME:rex::base>")
  set(base_name "${CMAKE_SHARED_LIBRARY_PREFIX}rexbase")
  set(debug "$<STREQUAL:${base_file},${base_name}d${CMAKE_SHARED_LIBRARY_SUFFIX}>")
  set(relwithdebinfo "$<STREQUAL:${base_file},${base_name}rd${CMAKE_SHARED_LIBRARY_SUFFIX}>")
  set_target_properties(
    ${name} PROPERTIES OUTPUT_NAME "${name}$<${debug}:d>$<${relwithdebinfo}:rd>"
  )
  foreach (config IN ITEMS Debug Release RelWithDebInfo MinSizeRel ${CMAKE_CONFIGURATION_TYPES}
                           ${CMAKE_BUILD_TYPE}
  )
    string(TOUPPER "${config}" config)
    set_target_properties(${name} PROPERTIES ${config}_POSTFIX "")
  endforeach ()

  _rexglue_set_module_properties(${name} ${properties})
endfunction ()

# rexglue_configure_module_target(<target> [HOST <host_target>])
#   - Title DLL module
# Output goes where the runtime files of HOST are staged (or to CMAKE_RUNTIME_OUTPUT_DIRECTORY) so
# the host's LoadUserModule finds it. The host is wired to depend on the module so a top-level
# build of the host pulls in all title DLLs. No runtime DLL staging here. The host's POST_BUILD
# copy covers shared dependencies.
function (rexglue_configure_module_target target_name)
  cmake_parse_arguments(ARG "" "HOST" "" ${ARGN})

  if (ARG_HOST)
    _rexglue_get_stage_dir(${ARG_HOST} stage_dir)
    set_target_properties(
      ${target_name}
      PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${stage_dir}
                 RUNTIME_OUTPUT_DIRECTORY ${stage_dir}
                 ARCHIVE_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:${ARG_HOST}>
    )
    # Defer add_dependencies so the host target may be declared after
    # this module call. Wrapping in EVAL CODE expands the variables now,
    # which DEFER CALL otherwise treats as literal argument text.
    cmake_language(
      EVAL CODE "cmake_language(DEFER CALL add_dependencies ${ARG_HOST} ${target_name})"
    )
  elseif (CMAKE_RUNTIME_OUTPUT_DIRECTORY)
    set_target_properties(
      ${target_name}
      PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
                 RUNTIME_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
                 ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
    )
  endif ()

  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${target_name} "$ORIGIN")
  endif ()

  rexglue_apply_target_settings(${target_name})
  rexglue_link_host_allocator(${target_name})
endfunction ()
