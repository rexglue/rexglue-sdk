# rexglue_module.cmake
#   rexglue_add_module(<name> <source>...) - SDK module library
#   rexglue_configure_module_target(<target> ...) - title DLL module
include_guard(GLOBAL)

include(${CMAKE_CURRENT_LIST_DIR}/rexglue_target.cmake)

# rexglue_add_module(<name> <source>...) - SDK module library
# Builds the sources into the shared library of the module <name>, under the file name the SDK
# loads it by. Every host of rexglue_configure_target gets a copy next to it.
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
  set(sources ${ARGN})
  list(REMOVE_AT sources 0)
  if (NOT sources)
    message(FATAL_ERROR "rexglue_add_module: module '${name}' has no sources")
  endif ()

  add_library(${name} SHARED ${sources})
  target_link_libraries(${name} PRIVATE rex::sdk)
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

  _rexglue_register_module(${name})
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
