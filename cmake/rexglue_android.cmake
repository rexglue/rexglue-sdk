# rexglue_android.cmake
#   rexglue_add_android_apk(<name> ...) - signed APK of an Android app
include_guard(GLOBAL)

# The API level an APK targets, from ANDROID_PLATFORM_LEVEL of the NDK toolchain file.
if (DEFINED ANDROID_PLATFORM_LEVEL)
  set(_rexglue_android_api ${ANDROID_PLATFORM_LEVEL})
else ()
  set(_rexglue_android_api ${CMAKE_SYSTEM_VERSION})
endif ()

# The SDK source tree and the installed package hold these files in the folder of this file.
set(_rexglue_android_manifest "${CMAKE_CURRENT_LIST_DIR}/android/AndroidManifest.xml.in")
set(_rexglue_android_activity
    "${CMAKE_CURRENT_LIST_DIR}/android/java/dev/rexglue/app/ReXActivity.java"
)

# Sets the _rexglue_android_* variables in the parent scope to the files an APK build runs. They are
# the android.jar of the target API level, aapt2, d8, zipalign and apksigner of the newest build
# tools, and javac, jar and keytool of the JDK. The Android SDK is the folder in the ANDROID_HOME
# environment variable. Fails configure when one is missing.
function (_rexglue_find_android_tools)
  if (CMAKE_HOST_WIN32)
    set(exe ".exe")
    set(bat ".bat")
  else ()
    set(exe "")
    set(bat "")
  endif ()
  find_package(Java COMPONENTS Development Runtime)
  if (NOT Java_JAVAC_EXECUTABLE
      OR NOT Java_JAR_EXECUTABLE
      OR NOT Java_JAVA_EXECUTABLE
  )
    message(FATAL_ERROR "rexglue_add_android_apk: a JDK with javac, jar and keytool is required")
  endif ()
  get_filename_component(jdk_bin "${Java_JAVA_EXECUTABLE}" DIRECTORY)
  if (NOT EXISTS "${jdk_bin}/keytool${exe}")
    message(FATAL_ERROR "rexglue_add_android_apk: keytool is not in ${jdk_bin}")
  endif ()

  set(sdk "$ENV{ANDROID_HOME}")
  if (NOT IS_DIRECTORY "${sdk}")
    message(FATAL_ERROR "rexglue_add_android_apk: ANDROID_HOME does not name the Android SDK "
                        "folder"
    )
  endif ()
  set(platform_jar "${sdk}/platforms/android-${_rexglue_android_api}/android.jar")
  if (NOT EXISTS "${platform_jar}")
    message(FATAL_ERROR "rexglue_add_android_apk: ${platform_jar} is missing. Install the "
                        "platform android-${_rexglue_android_api} of the Android SDK."
    )
  endif ()
  file(
    GLOB build_tools_versions
    LIST_DIRECTORIES true
    "${sdk}/build-tools/*"
  )
  list(
    SORT build_tools_versions
    COMPARE NATURAL
    ORDER DESCENDING
  )
  set(build_tools "")
  foreach (candidate IN LISTS build_tools_versions)
    if (EXISTS "${candidate}/aapt2${exe}"
        AND EXISTS "${candidate}/d8${bat}"
        AND EXISTS "${candidate}/zipalign${exe}"
        AND EXISTS "${candidate}/apksigner${bat}"
    )
      set(build_tools "${candidate}")
      break()
    endif ()
  endforeach ()
  if (NOT build_tools)
    message(FATAL_ERROR "rexglue_add_android_apk: no build tools with aapt2, d8, zipalign and "
                        "apksigner in ${sdk}/build-tools"
    )
  endif ()
  set(_rexglue_android_platform_jar
      "${platform_jar}"
      PARENT_SCOPE
  )
  foreach (tool IN ITEMS aapt2 zipalign)
    set(_rexglue_android_${tool}
        "${build_tools}/${tool}${exe}"
        PARENT_SCOPE
    )
  endforeach ()
  foreach (tool IN ITEMS d8 apksigner)
    set(_rexglue_android_${tool}
        "${build_tools}/${tool}${bat}"
        PARENT_SCOPE
    )
  endforeach ()
  set(_rexglue_android_keytool
      "${jdk_bin}/keytool${exe}"
      PARENT_SCOPE
  )
endfunction ()

# Adds the target rexglue_android_dex, which compiles the activity class and the SDL classes into
# one classes.dex shared by every APK of the build. Sets _rexglue_android_dex in the parent scope to
# its path.
function (_rexglue_add_android_dex)
  set(dir "${CMAKE_BINARY_DIR}/rexglue_android/java")
  set(dex "${dir}/classes.dex")
  if (NOT TARGET rexglue_android_dex)
    if (CMAKE_HOST_WIN32)
      set(separator "$<SEMICOLON>")
    else ()
      set(separator ":")
    endif ()
    set(sdl_jar "$<TARGET_PROPERTY:SDL3::Jar,JAR_FILE>")
    add_custom_command(
      OUTPUT "${dex}"
      COMMAND ${CMAKE_COMMAND} -E rm -rf "${dir}/classes"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${dir}/classes"
      COMMAND
        ${Java_JAVAC_EXECUTABLE} -encoding UTF-8 --release 17 -classpath
        "${sdl_jar}${separator}${_rexglue_android_platform_jar}" -d "${dir}/classes"
        "${_rexglue_android_activity}"
      COMMAND ${Java_JAR_EXECUTABLE} cf "${dir}/rexglue.jar" -C "${dir}/classes" .
      COMMAND ${_rexglue_android_d8} --min-api ${_rexglue_android_api} --lib
              "${_rexglue_android_platform_jar}" --output "${dir}" "${dir}/rexglue.jar" "${sdl_jar}"
      DEPENDS "${_rexglue_android_activity}" "${sdl_jar}"
      COMMENT "Compiling the Android activity and the SDL classes to classes.dex"
      VERBATIM
    )
    add_custom_target(
      rexglue_android_dex
      DEPENDS "${dex}"
      COMMENT "Android classes.dex"
    )
    if (TARGET SDL3-jar)
      add_dependencies(rexglue_android_dex SDL3-jar)
    endif ()
  endif ()
  set(_rexglue_android_dex
      "${dex}"
      PARENT_SCOPE
  )
endfunction ()

# Sets _rexglue_android_keystore in the parent scope to the debug key that signs APKs. It is the
# debug.keystore in the .android folder of the home folder, which the Android SDK tools create and
# use, or a key the build creates in its own folder when that file is missing.
function (_rexglue_android_debug_keystore)
  set(home "$ENV{HOME}")
  if (CMAKE_HOST_WIN32 AND home STREQUAL "")
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}" home)
  endif ()
  set(keystore "${home}/.android/debug.keystore")
  if (home STREQUAL "" OR NOT EXISTS "${keystore}")
    set(keystore "${CMAKE_BINARY_DIR}/rexglue_android/debug.keystore")
    if (NOT TARGET rexglue_android_keystore)
      message(STATUS "Android APKs are signed with a new debug key at ${keystore}")
      add_custom_command(
        OUTPUT "${keystore}"
        COMMAND
          ${_rexglue_android_keytool} -genkeypair -keystore "${keystore}" -storetype PKCS12
          -storepass android -keypass android -alias androiddebugkey -keyalg RSA -keysize 2048
          -validity 10000 -dname "CN=Android Debug,O=Android,C=US"
        COMMENT "Creating an Android debug key"
        VERBATIM
      )
      add_custom_target(
        rexglue_android_keystore
        DEPENDS "${keystore}"
        COMMENT "Android debug key"
      )
    endif ()
  endif ()
  set(_rexglue_android_keystore
      "${keystore}"
      PARENT_SCOPE
  )
endfunction ()

# Sets out_files in the parent scope to the native libraries of an APK, out_depends to the files
# among them that exist before the library target builds, and out_targets to the targets this build
# creates among them. The libraries are the library target, the shared SDL3 library,
# libc++_shared.so of the NDK, every file rexglue_get_runtime_files lists for the target and every
# entry of the list named by extra, which holds targets and file paths. The library target copies
# the files of rexglue_get_runtime_files after its link, and a dependency on the target orders them.
function (_rexglue_android_apk_libraries target_name extra out_files out_depends out_targets)
  set(files "$<TARGET_FILE:${target_name}>" "$<TARGET_FILE:SDL3::SDL3-shared>")
  set(triple "${CMAKE_LIBRARY_ARCHITECTURE}")
  if (NOT triple)
    set(triple "${ANDROID_TOOLCHAIN_NAME}")
  endif ()
  set(stl "${CMAKE_SYSROOT}/usr/lib/${triple}/libc++_shared.so")
  if (NOT EXISTS "${stl}")
    message(FATAL_ERROR "rexglue_add_android_apk: ${stl} is missing")
  endif ()
  list(APPEND files "${stl}")
  set(targets ${target_name})
  if (TARGET SDL3-shared)
    list(APPEND targets SDL3-shared)
  endif ()
  foreach (library IN LISTS ${extra})
    if (TARGET ${library})
      list(APPEND files "$<TARGET_FILE:${library}>")
      get_target_property(aliased ${library} ALIASED_TARGET)
      get_target_property(imported ${library} IMPORTED)
      if (aliased)
        list(APPEND targets ${aliased})
      elseif (NOT imported)
        list(APPEND targets ${library})
      endif ()
    else ()
      list(APPEND files "${library}")
    endif ()
  endforeach ()
  set(${out_depends}
      "${files}"
      PARENT_SCOPE
  )
  rexglue_get_runtime_files(${target_name} runtime_files)
  list(APPEND files ${runtime_files})
  set(${out_files}
      "${files}"
      PARENT_SCOPE
  )
  set(${out_targets}
      "${targets}"
      PARENT_SCOPE
  )
endfunction ()

# Writes <dir>/<config>/AndroidManifest.xml for each configuration. The activity loads the library
# target first and the shared SDL3 library after it. The SDL3 library of an installed package is an
# imported target with no output name, and its name comes from the file name of its first imported
# configuration.
function (_rexglue_android_apk_manifest dir target_name apk_package apk_label)
  get_target_property(sdl_imported SDL3::SDL3-shared IMPORTED)
  if (sdl_imported)
    get_target_property(sdl_configs SDL3::SDL3-shared IMPORTED_CONFIGURATIONS)
    set(sdl_file "")
    if (sdl_configs)
      list(GET sdl_configs 0 sdl_config)
      string(TOUPPER "${sdl_config}" sdl_config)
      get_target_property(sdl_file SDL3::SDL3-shared IMPORTED_LOCATION_${sdl_config})
    endif ()
    if (NOT sdl_file)
      get_target_property(sdl_file SDL3::SDL3-shared IMPORTED_LOCATION)
    endif ()
    if (NOT sdl_file)
      message(FATAL_ERROR "rexglue_add_android_apk: SDL3::SDL3-shared has no library file")
    endif ()
    cmake_path(GET sdl_file STEM sdl_name)
    string(REGEX REPLACE "^lib" "" sdl_name "${sdl_name}")
  else ()
    set(sdl_name "$<TARGET_FILE_BASE_NAME:SDL3::SDL3-shared>")
  endif ()
  set(apk_libraries "$<TARGET_FILE_BASE_NAME:${target_name}>,${sdl_name}")
  configure_file("${_rexglue_android_manifest}" "${dir}/AndroidManifest.xml.in" @ONLY)
  file(
    GENERATE
    OUTPUT "${dir}/$<CONFIG>/AndroidManifest.xml"
    INPUT "${dir}/AndroidManifest.xml.in"
  )
endfunction ()

# rexglue_add_android_apk(<name> TARGET <library> PACKAGE <id> LABEL <text>
#                         [LIBRARIES <target or file>...])
# Adds the target <name>, which builds <name>.apk in <build folder>/<name>/<config>. The APK holds
# the shared library TARGET, which defines SDL_main, the shared SDL3 library, libc++_shared.so of
# the NDK, every file rexglue_get_runtime_files lists for TARGET and every LIBRARIES entry in
# lib/<ABI>. LIBRARIES takes targets and file paths. The activity is dev.rexglue.app.ReXActivity.
# The APK is signed with the debug key of the home folder, see _rexglue_android_debug_keystore.
function (rexglue_add_android_apk apk_name)
  cmake_parse_arguments(PARSE_ARGV 1 arg "" "TARGET;PACKAGE;LABEL" "LIBRARIES")
  if (arg_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "rexglue_add_android_apk: '${arg_UNPARSED_ARGUMENTS}' is not accepted")
  endif ()
  if (NOT ANDROID)
    message(FATAL_ERROR "rexglue_add_android_apk: the build does not target Android")
  endif ()
  if (NOT arg_TARGET
      OR NOT arg_PACKAGE
      OR NOT arg_LABEL
  )
    message(FATAL_ERROR "rexglue_add_android_apk: TARGET, PACKAGE and LABEL are required")
  endif ()
  if (NOT TARGET SDL3::Jar)
    message(FATAL_ERROR "rexglue_add_android_apk: SDL built no SDL3.jar. It needs a JDK and the "
                        "Android SDK in ANDROID_HOME at configure time."
    )
  endif ()

  _rexglue_find_android_tools()
  _rexglue_add_android_dex()
  _rexglue_android_debug_keystore()
  _rexglue_android_apk_libraries(
    ${arg_TARGET} arg_LIBRARIES libraries library_files library_targets
  )
  set(dir "${CMAKE_CURRENT_BINARY_DIR}/${apk_name}")
  _rexglue_android_apk_manifest("${dir}" ${arg_TARGET} "${arg_PACKAGE}" "${arg_LABEL}")

  set(out "${dir}/$<CONFIG>")
  set(stage "${out}/stage")
  set(abi_dir "${stage}/lib/${ANDROID_ABI}")
  add_custom_command(
    OUTPUT "${out}/${apk_name}.apk"
    COMMAND ${CMAKE_COMMAND} -E rm -rf "${stage}" "${out}/unaligned.apk" "${out}/aligned.apk"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${abi_dir}"
    COMMAND
      ${_rexglue_android_aapt2} link -I "${_rexglue_android_platform_jar}" --manifest
      "${out}/AndroidManifest.xml" --min-sdk-version ${_rexglue_android_api} --target-sdk-version
      ${_rexglue_android_api} $<$<CONFIG:Debug>:--debug-mode> -o "${out}/unaligned.apk"
    COMMAND ${CMAKE_COMMAND} -E copy "${_rexglue_android_dex}" "${stage}/classes.dex"
    COMMAND ${CMAKE_COMMAND} -E copy ${libraries} "${abi_dir}"
    COMMAND ${Java_JAR_EXECUTABLE} --update --no-manifest --file "${out}/unaligned.apk" -C
            "${stage}" classes.dex -C "${stage}" lib
    COMMAND ${_rexglue_android_zipalign} -f -p 4 "${out}/unaligned.apk" "${out}/aligned.apk"
    COMMAND
      ${_rexglue_android_apksigner} sign --ks "${_rexglue_android_keystore}" --ks-pass pass:android
      --key-pass pass:android --ks-key-alias androiddebugkey --out "${out}/${apk_name}.apk"
      "${out}/aligned.apk"
    DEPENDS "${out}/AndroidManifest.xml" "${_rexglue_android_dex}" "${_rexglue_android_keystore}"
            ${library_files}
    COMMENT "Packaging ${apk_name}.apk"
    COMMAND_EXPAND_LISTS VERBATIM
  )
  add_custom_target(
    ${apk_name}
    DEPENDS "${out}/${apk_name}.apk"
    COMMENT "Android APK ${apk_name}"
  )
  add_dependencies(${apk_name} rexglue_android_dex ${library_targets})
  if (TARGET rexglue_android_keystore)
    add_dependencies(${apk_name} rexglue_android_keystore)
  endif ()
endfunction ()
