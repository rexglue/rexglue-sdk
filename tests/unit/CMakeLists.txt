set(CMAKE_FOLDER "tests/unit")

file(
  GLOB_RECURSE _rex_unit_test_sources
  RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
  CONFIGURE_DEPENDS "*_test.cpp"
)
list(FILTER _rex_unit_test_sources EXCLUDE REGEX
     "^((gpu/d3d12|kernel/cross_module)/|gpu/xd3d_renderer_test)"
)
list(
  APPEND
  _rex_unit_test_sources
  benchmark_pool.cpp
  crash_child_runner.cpp
  kernel/kernel_fixture.cpp
  test_logger.cpp
  test_memory.cpp
  thread_wait_state.cpp
)

# An Android app loads the tests as a shared library and SDL calls SDL_main in android_main.cpp.
# The unit_tests executable calls the same SDL_main for runs from adb shell.
if (ANDROID)
  add_library(unit_tests SHARED ${_rex_unit_test_sources} android_main.cpp)
  set(_rex_unit_test_catch2 Catch2::Catch2)
else ()
  add_executable(unit_tests ${_rex_unit_test_sources})
  set(_rex_unit_test_catch2 Catch2::Catch2WithMain)
endif ()

target_sources(
  unit_tests
  PRIVATE ${PROJECT_SOURCE_DIR}/src/gpu/xenos/null/null_command_processor.cpp
          ${PROJECT_SOURCE_DIR}/tests/code_image.cpp
          ${PROJECT_SOURCE_DIR}/tests/variant_project.cpp
          ${PROJECT_SOURCE_DIR}/tests/object_app.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/graphics_system.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/present_thread.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/null/null_xenos_graphics_driver.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/vulkan/builtin_geometry_shader.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/vulkan/tessellation_glsl.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_builder.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_translator.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_translator_alu.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_translator_fetch.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_translator_memexport.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/spirv_translator_rb.cpp
          ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/render_target/edram_dump_shader.cpp
          $<TARGET_OBJECTS:rexglue-objects>
          $<TARGET_OBJECTS:rexcodegen-objects>
          $<TARGET_OBJECTS:rexkernel-objects>
          $<TARGET_OBJECTS:rexxam-objects>
          $<TARGET_OBJECTS:rexxbdm-objects>
          $<TARGET_OBJECTS:rexapp-objects>
          $<TARGET_OBJECTS:rexhid-objects>
          $<TARGET_OBJECTS:rexapu-objects>
          $<TARGET_OBJECTS:rexui-objects>
          $<TARGET_OBJECTS:rexfilesystem-objects>
)

# The DXBC translator, which the D3D12 driver builds into its own module.
if (REXGLUE_GPU_D3D12)
  file(GLOB _d3d12_test_sources CONFIGURE_DEPENDS "gpu/d3d12/*_test.cpp")
  set(_dxbc_checksum ${PROJECT_SOURCE_DIR}/thirdparty/dxbc/DXBCChecksum.cpp)
  target_sources(
    unit_tests
    PRIVATE ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc_translator.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc_translator_alu.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc_translator_fetch.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc_translator_memexport.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/shader/dxbc_translator_om.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/d3d12/builtin_geometry_shader.cpp
            ${PROJECT_SOURCE_DIR}/src/gpu/xenos/d3d12/tessellation.cpp
            ${_dxbc_checksum}
            ${_d3d12_test_sources}
  )
  target_include_directories(unit_tests PRIVATE ${PROJECT_SOURCE_DIR})
  target_link_libraries(unit_tests PRIVATE rexgpu-xenos-dxbc)
  set_source_files_properties(
    ${_dxbc_checksum} PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS -w
  )
endif ()

# The module object files are shared with the DLLs, so they mark the symbols of the other modules as
# imported, and this link finds them local.
if (MSVC)
  target_link_options(unit_tests PRIVATE "LINKER:/IGNORE:4217")
endif ()

target_include_directories(
  unit_tests
  PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/tests ${PROJECT_SOURCE_DIR}/thirdparty
          ${PROJECT_SOURCE_DIR}/thirdparty/disasm ${CMAKE_CURRENT_SOURCE_DIR}
          $<TARGET_PROPERTY:rexkernel-objects,INTERFACE_INCLUDE_DIRECTORIES>
)
target_include_directories(
  unit_tests SYSTEM
  PRIVATE $<TARGET_PROPERTY:rexcodegen-objects,INTERFACE_SYSTEM_INCLUDE_DIRECTORIES>
)
# CLI11 instantiates std::wstring_convert, which libc++ marks deprecated
target_include_directories(unit_tests SYSTEM PRIVATE ${PROJECT_SOURCE_DIR}/thirdparty/cli11/include)

target_link_libraries(
  unit_tests
  PRIVATE rexgpu-xenos-base
          rexgpu-xenos-spirv
          glslang::SPIRV
          rexppc
          excrypt
          mspack
          rexshadergen
          rexgpu
          rexbase
          simde
          disasm
          tlsf
          libavcodec
          libavutil
          SDL3::SDL3
          tomlplusplus
          xxHash::xxhash
          zstd-compress
          smolv
          ${_rex_unit_test_catch2}
          SDL3::Headers
          rex-vulkan-headers
          rexmod-test-unwind
)
target_compile_definitions(
  unit_tests PRIVATE REX_BUILDING_KERNEL REX_BUILDING_XAM REX_BUILDING_APP REX_BUILDING_HID
                     REX_BUILDING_UI
)
if (WIN32)
  target_link_libraries(unit_tests PRIVATE ws2_32 winmm)
endif ()
if (APPLE)
  # The Metal device that draws with the libraries of the shadergen tests.
  target_sources(unit_tests PRIVATE gpu/hlsl_metal_run.mm)
  set_source_files_properties(
    gpu/hlsl_metal_run.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc" SKIP_PRECOMPILE_HEADERS ON
  )
  target_link_libraries(
    unit_tests PRIVATE "-framework CoreFoundation" "-framework Foundation" "-framework Metal"
  )
endif ()

target_include_directories(
  unit_tests SYSTEM
  PRIVATE $<TARGET_PROPERTY:SPIRV,INTERFACE_INCLUDE_DIRECTORIES>
          $<TARGET_PROPERTY:renderdoc,INTERFACE_INCLUDE_DIRECTORIES>
          $<TARGET_PROPERTY:smolv,INTERFACE_INCLUDE_DIRECTORIES>
)

rex_target_pch(unit_tests <rex_test.h>)

# On Android the tests resolve these relative paths with ResolveTestPath and ResolveTestDataPath in
# tests/fixture_dir.h, the libraries from the folder of rexbase and the data from the app root.
if (ANDROID)
  set(_rex_test_base_folder ".")
  set(_rex_test_kernel_path "$<TARGET_FILE_NAME:rexkernel>")
  set(_rex_test_xam_path "$<TARGET_FILE_NAME:rexxam>")
  set(_rex_test_xbdm_path "$<TARGET_FILE_NAME:rexxbdm>")
  set(_rex_test_fixture_dir "fixtures/filesystem")
  set(_rex_test_console_fixture_dir "fixtures/xenos_console")
  set(_rex_test_xma_fixture_dir "fixtures/xma_console")
  set(_rex_test_hook_dir "variants_generated")
else ()
  set(_rex_test_base_folder "$<TARGET_FILE_DIR:rexbase>")
  set(_rex_test_kernel_path "$<TARGET_FILE:rexkernel>")
  set(_rex_test_xam_path "$<TARGET_FILE:rexxam>")
  set(_rex_test_xbdm_path "$<TARGET_FILE:rexxbdm>")
  set(_rex_test_fixture_dir "${PROJECT_SOURCE_DIR}/tests/fixtures/filesystem")
  set(_rex_test_console_fixture_dir "${PROJECT_SOURCE_DIR}/tests/fixtures/xenos_console")
  set(_rex_test_xma_fixture_dir "${PROJECT_SOURCE_DIR}/tests/fixtures/xma_console")
  set(_rex_test_hook_dir "${CMAKE_CURRENT_SOURCE_DIR}/ppc/variants_generated")
endif ()

target_compile_definitions(
  unit_tests
  PRIVATE REX_TEST_BASE_FOLDER="${_rex_test_base_folder}"
          REX_TEST_KERNEL_PATH="${_rex_test_kernel_path}"
          REX_TEST_XAM_PATH="${_rex_test_xam_path}"
          REX_TEST_XBDM_PATH="${_rex_test_xbdm_path}"
          REX_TEST_RECOMPILED_A_NAME="$<TARGET_FILE_BASE_NAME:rexmod-test-recompiled-a>"
          REX_TEST_RECOMPILED_B_NAME="$<TARGET_FILE_BASE_NAME:rexmod-test-recompiled-b>"
          REXGLUE_FIXTURE_DIR="${_rex_test_fixture_dir}"
          REXGLUE_CONSOLE_FIXTURE_DIR="${_rex_test_console_fixture_dir}"
          REXGLUE_XMA_FIXTURE_DIR="${_rex_test_xma_fixture_dir}"
)

# Links the rexkernel library, as the cross modules do, and none of the kernel objects.
add_executable(
  cross_module_tests
  test_memory.cpp kernel/cross_module/cross_module_import_test.cpp
  kernel/cross_module/hook_override_test.cpp kernel/kernel_fixture.cpp gpu/xd3d_renderer_test.cpp
)
target_include_directories(
  cross_module_tests PRIVATE ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/tests
                             ${PROJECT_SOURCE_DIR}/thirdparty ${CMAKE_CURRENT_SOURCE_DIR}
)
target_include_directories(
  cross_module_tests SYSTEM PRIVATE $<TARGET_PROPERTY:NRI,INTERFACE_INCLUDE_DIRECTORIES>
)
target_link_libraries(
  cross_module_tests
  PRIVATE rexshadergen
          smolv
          rexcodegen
          rexkernel
          rexapp
          rexppc
          excrypt
          simde
          rexbase
          rexgpu-xd3d
          rex-vulkan-headers
          Catch2::Catch2WithMain
)
target_compile_definitions(
  cross_module_tests
  PRIVATE REX_TEST_REAL_MODULES
          REX_TEST_CROSS_EXPORTER_NAME="$<TARGET_FILE_BASE_NAME:rexmod-test-cross-exporter>"
          REX_TEST_CROSS_IMPORTER_NAME="$<TARGET_FILE_BASE_NAME:rexmod-test-cross-importer>"
)
target_compile_options(
  cross_module_tests PRIVATE -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING
                             -UREXGLUE_ENABLE_PERF_COUNTERS
)
rex_target_pch(cross_module_tests <rex/kernel/title_runtime.h> <rex/ppc/context.h>)
add_dependencies(
  cross_module_tests
  rexfilesystem
  rexapu
  rexhid
  rexui
  rexgpu
  rexxam
  rexxbdm
  rexmod-test-cross-exporter
  rexmod-test-cross-importer
)
set_target_properties(
  cross_module_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)
rexglue_link_host_allocator(cross_module_tests)
# The XD3D tests need a newer Direct3D 12 than that of Windows 10, and run with its debug layer.
if (WIN32)
  _rexglue_use_agility_sdk(cross_module_tests D3D12 FALSE)
  add_custom_command(
    TARGET cross_module_tests
    POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different "${REXGLUE_AGILITY_DIR}/d3d12SDKLayers.dll"
            "$<TARGET_FILE_DIR:cross_module_tests>/D3D12"
    VERBATIM
  )
endif ()
if (UNIX AND NOT APPLE)
  rexglue_set_rpath(cross_module_tests "$ORIGIN")
endif ()

add_executable(rex-crash-test crash_child.cpp crash_child_recompiled_code.cpp)
rexglue_link_host_allocator(rex-crash-test)
if (WIN32)
  set_source_files_properties(
    crash_child_recompiled_code.cpp PROPERTIES COMPILE_OPTIONS -fasync-exceptions
  )
else ()
  set_source_files_properties(
    crash_child_recompiled_code.cpp PROPERTIES COMPILE_OPTIONS -fasynchronous-unwind-tables
  )
endif ()
target_link_libraries(rex-crash-test PRIVATE rexkernel)
target_include_directories(rex-crash-test PRIVATE ${PROJECT_SOURCE_DIR}/src)
set_target_properties(
  rex-crash-test PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)
# An Android app can run a program only from its native library folder, and the package manager
# extracts only files named lib*.so into that folder.
if (ANDROID)
  set_target_properties(rex-crash-test PROPERTIES OUTPUT_NAME librex-crash-test SUFFIX .so)
endif ()
if (UNIX AND NOT APPLE)
  rexglue_set_rpath(rex-crash-test "$ORIGIN")
endif ()

add_dependencies(
  unit_tests
  rexkernel
  rexapp
  rexfilesystem
  rexapu
  rexhid
  rexui
  rexgpu
  rexxam
  rexxbdm
  rexgpu-xenos-null
  rexgpu-xenos-vulkan
  rex-sample-console
  rex-sample-title
  rex-crash-test
)
if (TARGET rexgpu-xenos-d3d12)
  add_dependencies(unit_tests rexgpu-xenos-d3d12)
endif ()

add_dependencies(
  unit_tests
  rexmod-test-nomodule
  rexmod-test-alloc
  rexmod-test-graphics
  rexapu-sdl3
  rexhid-sdl3
  rexui-sdl3
  rexmod-test-recompiled-a
  rexmod-test-recompiled-b
  rexmodule-test-good
  rexmodule-test-dyninit
  rexmodule-test-reload
  rexmodule-test-otherbuild
  rexmodule-test-unknownbuild
  rexmodule-test-requiresnewer
  rexmodule-test-othermodule
  rexmodule-test-othername
  rexmodule-test-aftermissing
)
if (WIN32)
  add_dependencies(unit_tests rexhid-xinput)
endif ()

target_compile_options(
  unit_tests PRIVATE -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING -UREXGLUE_ENABLE_PERF_COUNTERS
)
# Tells the tests that the SDK objects they link have perf counters.
if (REXGLUE_ENABLE_PERF_COUNTERS)
  target_compile_definitions(
    unit_tests PRIVATE $<$<NOT:$<CONFIG:Release>>:REX_TEST_PERF_COUNTERS_BUILD>
  )
endif ()

set_target_properties(
  unit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
                        LIBRARY_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
)
rexglue_link_host_allocator(unit_tests)
if (UNIX AND NOT APPLE)
  rexglue_set_rpath(unit_tests "$ORIGIN")
endif ()

if (ANDROID)
  target_link_libraries(unit_tests PRIVATE log)

  add_executable(unit_tests_cli unit_tests_cli.cpp)
  target_link_libraries(unit_tests_cli PRIVATE unit_tests rexbase)
  rexglue_link_host_allocator(unit_tests_cli)
  set_target_properties(
    unit_tests_cli PROPERTIES OUTPUT_NAME unit_tests RUNTIME_OUTPUT_DIRECTORY
                                                     $<TARGET_FILE_DIR:rexkernel>
  )
  rexglue_set_rpath(unit_tests_cli "$ORIGIN")

  # The test APK holds every library and module the tests load. Fixtures are pushed to the app
  # root, see ResolveTestDataPath in tests/fixture_dir.h.
  include(${PROJECT_SOURCE_DIR}/cmake/rexglue_android.cmake)
  rexglue_add_android_apk(
    rexglue-tests
    TARGET unit_tests
    PACKAGE dev.rexglue.tests
    LABEL "ReXGlue tests"
    LIBRARIES rexbase
              rexppc
              rexkernel
              rexapp
              rexfilesystem
              rexapu
              rexhid
              rexui
              rexgpu
              rexxam
              rexxbdm
              rexgpu-xenos-null
              rexgpu-xenos-vulkan
              rexapu-sdl3
              rexhid-sdl3
              rexui-sdl3
              TracyClient
              rex-crash-test
              rexmod-test-nomodule
              rexmod-test-alloc
              rexmod-test-unwind
              rexmod-test-graphics
              rexmod-test-recompiled-a
              rexmod-test-recompiled-b
              rexmodule-test-good
              rexmodule-test-dyninit
              rexmodule-test-reload
              rexmodule-test-otherbuild
              rexmodule-test-unknownbuild
              rexmodule-test-requiresnewer
              rexmodule-test-othermodule
              rexmodule-test-othername
              rexmodule-test-aftermissing
  )
endif ()

add_library(
  profile-macros-enabled OBJECT EXCLUDE_FROM_ALL base/profile_macros_on/profiling_enabled.cpp
)
target_link_libraries(profile-macros-enabled PRIVATE rexbase)
add_test(NAME "unit.raw memory audit lists current sites"
         COMMAND ${CMAKE_COMMAND} -DREXGLUE_ROOT=${PROJECT_SOURCE_DIR} -P
                 ${PROJECT_SOURCE_DIR}/cmake/rexglue_raw_memory_audit.cmake
)
set_tests_properties("unit.raw memory audit lists current sites" PROPERTIES WILL_FAIL TRUE)

add_test(NAME "unit.compile: profiling macros compile with profiling enabled"
         COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target
                 profile-macros-enabled
)
set_tests_properties(
  "unit.compile: profiling macros compile with profiling enabled" PROPERTIES RESOURCE_LOCK
                                                                             nested_build
)

add_library(stack-frame-push-value OBJECT EXCLUDE_FROM_ALL ppc/stack_frame_fail/push_value.cpp)
target_link_libraries(stack-frame-push-value PRIVATE rexkernel)
add_test(NAME "unit.compile: StackFrame accepts a push of a value"
         COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target
                 stack-frame-push-value
)
set_tests_properties(
  "unit.compile: StackFrame accepts a push of a value" PROPERTIES RESOURCE_LOCK nested_build
)
foreach (_case IN ITEMS pointer mapped_ptr pointer_array mapped_ptr_array)
  string(REPLACE "_" "-" _target "stack-frame-push-${_case}")
  add_library(${_target} OBJECT EXCLUDE_FROM_ALL ppc/stack_frame_fail/push_${_case}.cpp)
  target_link_libraries(${_target} PRIVATE rexkernel)
  set_target_properties(${_target} PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
  add_test(NAME "unit.compile: StackFrame rejects a push of a ${_case}"
           COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target
                   ${_target}
  )
  set_tests_properties(
    "unit.compile: StackFrame rejects a push of a ${_case}"
    PROPERTIES PASS_REGULAR_EXPRESSION "StackFrame cannot push a pointer or a MappedPtr"
               RESOURCE_LOCK nested_build
  )
endforeach ()

add_library(
  midasm-macro-accepts-attachment OBJECT EXCLUDE_FROM_ALL
                                         ppc/midasm_macro_fail/accepts_attachment.cpp
)
target_link_libraries(midasm-macro-accepts-attachment PRIVATE rexkernel)
add_test(NAME "unit.compile: midasm accepts an attachment that fits"
         COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target
                 midasm-macro-accepts-attachment
)
set_tests_properties(
  "unit.compile: midasm accepts an attachment that fits" PROPERTIES RESOURCE_LOCK nested_build
)
add_executable(midasm-generated-hooks EXCLUDE_FROM_ALL ppc/midasm_generated/generated_hooks.cpp)
rexglue_link_host_allocator(midasm-generated-hooks)
target_include_directories(
  midasm-generated-hooks PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/midasm_generated
)
target_link_libraries(midasm-generated-hooks PRIVATE rexkernel)
# The test below builds this target after unit_tests writes declarations.inc, so rexglue_tests
# leaves it out.
set_target_properties(
  midasm-generated-hooks
  PROPERTIES EXPORT_COMPILE_COMMANDS OFF
             RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
             REXGLUE_BUILT_BY_TEST ON
)
if (UNIX AND NOT APPLE)
  rexglue_set_rpath(midasm-generated-hooks "$ORIGIN")
endif ()
add_test(
  NAME "unit.compile: midasm generated hooks run against their bodies"
  COMMAND
    ${CMAKE_COMMAND} -DUNIT_TESTS=$<TARGET_FILE:unit_tests>
    -DUNIT_TESTS_DIR=$<TARGET_FILE_DIR:unit_tests>
    -DGENERATED_DIR=${CMAKE_CURRENT_BINARY_DIR}/midasm_generated -DBUILD_DIR=${CMAKE_BINARY_DIR}
    -DCONFIG=$<CONFIG> -DHOOKS=$<TARGET_FILE:midasm-generated-hooks> -P
    ${CMAKE_CURRENT_SOURCE_DIR}/ppc/midasm_generated/build_generated_hooks.cmake
)
set_tests_properties(
  "unit.compile: midasm generated hooks run against their bodies" PROPERTIES RESOURCE_LOCK
                                                                             nested_build
)
set(_variants_dir ${CMAKE_CURRENT_BINARY_DIR}/variants_generated)
set(_variants_sources ${_variants_dir}/generated/demo_variants.cpp
                      ${_variants_dir}/generated/demo_slots.cpp
)
foreach (_variant IN ITEMS global asia)
  foreach (_file IN ITEMS demo_init.cpp demo_register.cpp demo_recomp.0.cpp demo_slots.cpp)
    list(APPEND _variants_sources ${_variants_dir}/generated/${_variant}/${_file})
  endforeach ()
endforeach ()
set_source_files_properties(${_variants_sources} PROPERTIES GENERATED TRUE)
add_library(variants-generated-code OBJECT EXCLUDE_FROM_ALL ${_variants_sources})
target_include_directories(variants-generated-code PRIVATE ${_variants_dir}/generated)
target_link_libraries(variants-generated-code PRIVATE rexkernel)
if (WIN32)
  target_compile_options(variants-generated-code PRIVATE -fasync-exceptions)
else ()
  target_compile_options(variants-generated-code PRIVATE -fasynchronous-unwind-tables)
endif ()
add_executable(
  variants-generated-tests EXCLUDE_FROM_ALL
  test_memory.cpp ppc/variants_generated/variants_tests.cpp
  ppc/variants_generated/variants_hooks.cpp $<TARGET_OBJECTS:variants-generated-code>
)
add_executable(
  variants-missing-function EXCLUDE_FROM_ALL
  ppc/variants_generated/missing_hook.cpp ppc/variants_generated/variants_hooks.cpp
  $<TARGET_OBJECTS:variants-generated-code>
)
add_executable(
  variants-missing-sub-function EXCLUDE_FROM_ALL
  ppc/variants_generated/missing_sub_hook.cpp ppc/variants_generated/variants_hooks.cpp
  $<TARGET_OBJECTS:variants-generated-code>
)
# Sets the include folders, libraries and options of a test that links a generated variant tree.
function (rex_variants_test_target _target _generated)
  rexglue_link_host_allocator(${_target})
  target_include_directories(
    ${_target} PRIVATE ${_generated} ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/tests
                       ${PROJECT_SOURCE_DIR}/thirdparty ${CMAKE_CURRENT_SOURCE_DIR}
  )
  target_link_libraries(
    ${_target}
    PRIVATE rexcodegen
            rexkernel
            rexapp
            rexppc
            excrypt
            simde
            rexbase
            Catch2::Catch2WithMain
  )
  target_compile_options(
    ${_target} PRIVATE -UTRACY_ENABLE -UREXGLUE_ENABLE_PROFILING -UREXGLUE_ENABLE_PERF_COUNTERS
  )
  set_target_properties(
    ${_target}
    PROPERTIES EXPORT_COMPILE_COMMANDS OFF
               REXGLUE_BUILT_BY_TEST ON
               RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:rexkernel>
  )
  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${_target} "$ORIGIN")
  endif ()
endfunction ()

foreach (_target IN ITEMS variants-generated-tests variants-missing-function
                          variants-missing-sub-function
)
  rex_variants_test_target(${_target} ${_variants_dir}/generated)
endforeach ()
set_target_properties(
  variants-generated-code PROPERTIES EXPORT_COMPILE_COMMANDS OFF REXGLUE_BUILT_BY_TEST ON
)
set(_single_dir ${CMAKE_CURRENT_BINARY_DIR}/variants_single)
set(_single_sources ${_single_dir}/generated/demo_variants.cpp
                    ${_single_dir}/generated/demo_slots.cpp
)
foreach (_file IN ITEMS demo_init.cpp demo_register.cpp demo_recomp.0.cpp demo_slots.cpp)
  list(APPEND _single_sources ${_single_dir}/generated/global/${_file})
endforeach ()
set_source_files_properties(${_single_sources} PROPERTIES GENERATED TRUE)
add_library(variants-single-code OBJECT EXCLUDE_FROM_ALL ${_single_sources})
target_include_directories(variants-single-code PRIVATE ${_single_dir}/generated)
target_link_libraries(variants-single-code PRIVATE rexkernel)
if (WIN32)
  target_compile_options(variants-single-code PRIVATE -fasync-exceptions)
else ()
  target_compile_options(variants-single-code PRIVATE -fasynchronous-unwind-tables)
endif ()
add_executable(
  variants-single-tests EXCLUDE_FROM_ALL ppc/variants_generated/single_tests.cpp
                                         $<TARGET_OBJECTS:variants-single-code>
)
rex_variants_test_target(variants-single-tests ${_single_dir}/generated)
set_target_properties(
  variants-single-code PROPERTIES EXPORT_COMPILE_COMMANDS OFF REXGLUE_BUILT_BY_TEST ON
)

target_compile_definitions(
  variants-generated-tests PRIVATE REX_TEST_REAL_MODULES
                                   REX_VARIANTS_PROJECT_DIR="${_variants_dir}"
)
target_compile_definitions(unit_tests PRIVATE REX_VARIANTS_HOOK_DIR="${_rex_test_hook_dir}")
add_dependencies(
  variants-generated-tests
  rexfilesystem
  rexapu
  rexhid
  rexui
  rexgpu
  rexxam
  rexxbdm
)
add_test(
  NAME "unit.compile: variants generated code runs against hooks"
  COMMAND
    ${CMAKE_COMMAND} -DUNIT_TESTS=$<TARGET_FILE:unit_tests>
    -DUNIT_TESTS_DIR=$<TARGET_FILE_DIR:unit_tests> -DPROJECT_DIR=${_variants_dir}
    -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG>
    -DTESTS=$<TARGET_FILE:variants-generated-tests> -P
    ${CMAKE_CURRENT_SOURCE_DIR}/ppc/variants_generated/build_variants.cmake
)
set_tests_properties(
  "unit.compile: variants generated code runs against hooks" PROPERTIES RESOURCE_LOCK nested_build
)
add_test(
  NAME "unit.compile: a manifest with one variant table links and runs a hook"
  COMMAND
    ${CMAKE_COMMAND} -DUNIT_TESTS=$<TARGET_FILE:unit_tests>
    -DUNIT_TESTS_DIR=$<TARGET_FILE_DIR:unit_tests> -DPROJECT_DIR=${_single_dir}
    -DBUILD_DIR=${CMAKE_BINARY_DIR} -DCONFIG=$<CONFIG> -DTESTS=$<TARGET_FILE:variants-single-tests>
    -P ${CMAKE_CURRENT_SOURCE_DIR}/ppc/variants_generated/build_single.cmake
)
set_tests_properties(
  "unit.compile: a manifest with one variant table links and runs a hook" PROPERTIES RESOURCE_LOCK
                                                                                     nested_build
)
set(_midasm_fail_cases
    "type_mismatch|register type does not fit its parameter"
    "pointer_float_register|register type does not fit its parameter"
    "unknown_register|register must be r0 to r31 except r1"
    "stack_pointer|register must be r0 to r31 except r1"
    "count_mismatch|register count must equal the body parameters"
    "hook_target|takes a target only for a branch body"
    "branch_without_target|needs the target of a branch body first"
    "bad_target|target must be a nonzero multiple of 4"
    "bad_placement|placement must be before or after"
    "bad_address|address must be a nonzero multiple of 4"
    "bad_parameter|A mid asm body takes u32"
)
foreach (_entry IN LISTS _midasm_fail_cases)
  string(REPLACE "|" ";" _parts "${_entry}")
  list(GET _parts 0 _case)
  list(GET _parts 1 _message)
  string(REPLACE "_" "-" _target "midasm-macro-${_case}")
  add_library(${_target} OBJECT EXCLUDE_FROM_ALL ppc/midasm_macro_fail/${_case}.cpp)
  target_link_libraries(${_target} PRIVATE rexkernel)
  set_target_properties(${_target} PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
  add_test(NAME "unit.compile: midasm rejects ${_case}"
           COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG> --target
                   ${_target}
  )
  set_tests_properties(
    "unit.compile: midasm rejects ${_case}" PROPERTIES PASS_REGULAR_EXPRESSION "${_message}"
                                                       RESOURCE_LOCK nested_build
  )
endforeach ()

foreach (_entry IN ITEMS "zero|needs a nonzero address" "misaligned|must be aligned for its type"
                         "negative|GuestAddressMustFitIn32Bits" "wide|GuestAddressMustFitIn32Bits"
)
  string(REPLACE "|" ";" _parts "${_entry}")
  list(GET _parts 0 _case)
  list(GET _parts 1 _message)
  set(_target guest-global-${_case})
  add_library(${_target} OBJECT EXCLUDE_FROM_ALL kernel/guest_global_fail/${_case}.cpp)
  target_link_libraries(${_target} PRIVATE rexkernel)
  set_target_properties(${_target} PROPERTIES EXPORT_COMPILE_COMMANDS OFF)
  set(_prefix "unit.compile: a guest global with a literal address")
  set(_test_name "${_prefix} keeps its compile time checks, ${_case}")
  add_test(NAME "${_test_name}" COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config
                                        $<CONFIG> --target ${_target}
  )
  set_tests_properties(
    "${_test_name}" PROPERTIES PASS_REGULAR_EXPRESSION "${_message}" RESOURCE_LOCK nested_build
  )
endforeach ()

include(Catch)
set(_unit_test_spec "")
if (REXGLUE_ENABLE_TSAN)
  set(_unit_test_spec TEST_SPEC "~[forced_stop]~[crash_report]")

  # TSan defers asynchronous signals, so the forced stop redirect cannot take effect
  catch_discover_tests(
    unit_tests
    DISCOVERY_MODE
    PRE_TEST
    TEST_SPEC
    "[crash_report]"
    TEST_PREFIX
    "unit."
    ADD_TAGS_AS_LABELS
    PROPERTIES
    TIMEOUT
    60
    ENVIRONMENT
    "TSAN_OPTIONS=handle_segv=0" # TSan takes SIGSEGV for its own report unless handle_segv is 0
  )
elseif (REXGLUE_ENABLE_SANITIZERS)
  set(_unit_test_spec TEST_SPEC "~[crash_report]")

  # UBSan installs its own fault handlers unless they are turned off
  catch_discover_tests(
    unit_tests
    DISCOVERY_MODE
    PRE_TEST
    TEST_SPEC
    "[crash_report]"
    TEST_PREFIX
    "unit."
    ADD_TAGS_AS_LABELS
    PROPERTIES
    TIMEOUT
    60
    ENVIRONMENT
    "UBSAN_OPTIONS=handle_segv=0:handle_sigbus=0:handle_abort=0:handle_sigfpe=0:handle_sigill=0"
  )
endif ()
# SDL_ASSERT=always_ignore makes SDL print an assert and go on instead of waiting on a dialog. A run
# with no display reaches an SDL assert on Windows.
# A [benchmark] case runs once here, with one sample and no warm up, to check that it runs. Its
# figures come only from the rextest_benchmark_all target, see Benchmarks in the contributing page.
catch_discover_tests(
  unit_tests
  DISCOVERY_MODE
  PRE_TEST
  ${_unit_test_spec}
  TEST_PREFIX
  "unit."
  ADD_TAGS_AS_LABELS
  EXTRA_ARGS
  --benchmark-samples
  1
  --benchmark-warmup-time
  0
  PROPERTIES
  TIMEOUT
  300
  ENVIRONMENT
  "SDL_ASSERT=always_ignore"
)
catch_discover_tests(
  cross_module_tests
  DISCOVERY_MODE
  PRE_TEST
  TEST_PREFIX
  "unit."
  ADD_TAGS_AS_LABELS
  EXTRA_ARGS
  --benchmark-samples
  1
  --benchmark-warmup-time
  0
  PROPERTIES
  TIMEOUT
  60
  ENVIRONMENT
  "SDL_ASSERT=always_ignore"
)
