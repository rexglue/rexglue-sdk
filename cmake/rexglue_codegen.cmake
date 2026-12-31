# _rexglue_record_generated_list(<file>)
# Adds the hash of a generated list to the record of the current project. Call it before the list is
# included, so that a list codegen writes during the configure differs from the record.
function (_rexglue_record_generated_list list)
  get_property(_record GLOBAL PROPERTY REXGLUE_GENERATED_LISTS_RECORD)
  set(_hash missing)
  if (EXISTS "${list}")
    file(SHA256 "${list}" _hash)
  endif ()
  file(APPEND "${_record}" "_rexglue_check_generated_list([==[${list}]==] ${_hash})\n")
endfunction ()

# _rexglue_prepare_generated_list(<file> <empty content>)
# Writes the empty content when codegen has not written the list, then records the list. The file is
# then a configure dependency, so the first codegen run that fills it regenerates the build files.
function (_rexglue_prepare_generated_list list empty_content)
  if (NOT EXISTS "${list}")
    file(WRITE "${list}" "${empty_content}")
  endif ()
  _rexglue_record_generated_list("${list}")
endfunction ()

# rexglue_add_codegen(<target>
#                     MANIFEST <manifest>
#                     OUTPUT_DIR <folder>
#                     WORKING_DIRECTORY <folder>
#                     TOOL <command...>
#                     [MAX_FILE_SIZE <bytes>]
#                     [SOURCES <files...>]
#                     [BYPRODUCTS <files...>]
#                     [LISTS_RECORD <file>])
# Runs the codegen tool as a build step. The tool writes the depfile into the build folder, and the
# step reruns when a listed input of the depfile, MAX_FILE_SIZE, the SDK version or the modules of
# the program change. The REXGLUE_PROGRAM_MODULES property of the target holds the names of these
# modules, and program_modules.txt in OUTPUT_DIR receives them for the tool. SOURCES are the
# generated files the step is ordered before. BYPRODUCTS are files the step writes that no target
# compiles, such as the shader cache objects, so that a deleted file reruns the step. The step
# writes sources.cmake and shaders.cmake, which rexglue_project creates empty at configure when they
# are missing. The files are configure dependencies, so a run that changes the list of sources
# regenerates the build files before anything compiles them. dll_targets.cmake is a configure
# dependency too, and it lists the sources.cmake of each DLL module as one. LISTS_RECORD is the
# record of the lists the configure read. A step after codegen compares it with the lists and
# regenerates the build files when they differ, which the file times miss when the codegen of
# another build folder writes a list during the configure. Stops the configure when
# generated/rexglue.cmake calls it, which is the file an earlier SDK wrote into a project.
function (rexglue_add_codegen target_name)
  cmake_parse_arguments(
    PARSE_ARGV 1 ARG "" "MANIFEST;OUTPUT_DIR;WORKING_DIRECTORY;MAX_FILE_SIZE;LISTS_RECORD"
    "TOOL;SOURCES;BYPRODUCTS"
  )
  # In a function, CMAKE_CURRENT_LIST_FILE is the file of the caller. rexglue_project calls this
  # function from the project's CMakeLists.txt, and only the earlier file calls it from a file
  # named generated/rexglue.cmake, so a project that follows the current layout never matches.
  cmake_path(GET CMAKE_CURRENT_LIST_FILE FILENAME _list_name)
  cmake_path(GET CMAKE_CURRENT_LIST_DIR FILENAME _list_folder)
  if (_list_name STREQUAL "rexglue.cmake" AND _list_folder STREQUAL "generated")
    string(REGEX REPLACE "_codegen$" "" _project_name "${target_name}")
    file(RELATIVE_PATH _output_folder "${CMAKE_CURRENT_SOURCE_DIR}" "${ARG_OUTPUT_DIR}")
    set(_output_option "")
    if (NOT _output_folder STREQUAL "generated")
      set(_output_option " OUTPUT_DIR ${_output_folder}")
    endif ()
    set(_version "<version>")
    if (REXGLUE_VERSION_STRING MATCHES "^([0-9]+[.][0-9]+[.][0-9]+)")
      set(_version "${CMAKE_MATCH_1}")
    endif ()
    message(
      FATAL_ERROR
        "This project includes generated/rexglue.cmake, which an earlier SDK wrote. The file holds "
        "an old copy of the setup functions, and the SDK no longer uses it. Make two edits:\n"
        "1. Delete generated/rexglue.cmake and generated/*/codegen.d.\n"
        "2. In CMakeLists.txt, replace include(generated/rexglue.cmake) with\n"
        "  if (REXSDK_DIR)\n"
        "    add_subdirectory(\"\${REXSDK_DIR}\" rexglue-sdk)\n"
        "  else ()\n"
        "    find_package(rexglue ${_version} REQUIRED CONFIG)\n"
        "  endif ()\n"
        "  rexglue_project(${_project_name}${_output_option})\n"
        "Leave out the REXSDK_DIR branch when the project only uses an installed SDK. "
        "See Updating a Project in the CMake reference page."
    )
  endif ()
  set(stamp "${ARG_OUTPUT_DIR}/codegen.build.stamp")
  set(source_list "${ARG_OUTPUT_DIR}/sources.cmake")
  set(shader_list "${ARG_OUTPUT_DIR}/shaders.cmake")
  set(dll_list "${ARG_OUTPUT_DIR}/dll_targets.cmake")
  set(depfile "${CMAKE_CURRENT_BINARY_DIR}/${target_name}.d")
  set(size_option "")
  if (ARG_MAX_FILE_SIZE)
    set(size_option "--max-file-size-bytes=${ARG_MAX_FILE_SIZE}")
  endif ()
  set(byproducts_option "")
  if (ARG_BYPRODUCTS)
    set(byproducts_option BYPRODUCTS ${ARG_BYPRODUCTS})
  endif ()
  set(version_file "${CMAKE_CURRENT_BINARY_DIR}/${target_name}.version")
  file(
    GENERATE
    OUTPUT "${version_file}"
    CONTENT "${REXGLUE_VERSION_STRING}"
  )
  set(modules_file "${ARG_OUTPUT_DIR}/program_modules.txt")
  file(
    GENERATE
    OUTPUT "${modules_file}"
    CONTENT "$<JOIN:$<TARGET_PROPERTY:${target_name},REXGLUE_PROGRAM_MODULES>,\n>\n"
  )
  add_custom_command(
    OUTPUT "${stamp}" "${source_list}" "${shader_list}" ${ARG_SOURCES} ${byproducts_option}
    COMMAND ${ARG_TOOL} codegen "${ARG_MANIFEST}" --depfile "${depfile}" ${size_option}
    DEPENDS "${version_file}" "${modules_file}"
    DEPFILE "${depfile}"
    WORKING_DIRECTORY "${ARG_WORKING_DIRECTORY}"
    COMMENT "Generating recompiled code for ${target_name}"
    VERBATIM
  )
  set(lists_stamp "")
  if (ARG_LISTS_RECORD)
    set(lists_stamp "${CMAKE_CURRENT_BINARY_DIR}/${target_name}.lists.stamp")
    if (NOT EXISTS "${lists_stamp}")
      file(TOUCH "${lists_stamp}")
    endif ()
    add_custom_command(
      OUTPUT "${lists_stamp}"
      COMMAND ${CMAKE_COMMAND} "-DRECORD=${ARG_LISTS_RECORD}" "-DSTAMP=${lists_stamp}" -P
              "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_codegen_check.cmake"
      DEPENDS "${stamp}" "${source_list}" "${ARG_LISTS_RECORD}"
      COMMENT "Checking the generated source lists for ${target_name}"
      VERBATIM
    )
    set_property(
      DIRECTORY
      APPEND
      PROPERTY CMAKE_CONFIGURE_DEPENDS "${lists_stamp}"
    )
  endif ()
  add_custom_target(
    ${target_name}
    COMMENT "Checking recompiled code for ${target_name}"
    DEPENDS "${stamp}" ${lists_stamp}
  )
  # The step lists only sources.cmake as an output, so a change of dll_targets.cmake or of a DLL
  # module's sources.cmake regenerates the build files on the next ninja invocation.
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${source_list}" "${shader_list}" "${dll_list}"
  )
endfunction ()
