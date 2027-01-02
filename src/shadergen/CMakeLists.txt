# Shader tool library. It holds the HLSL translator, the binding layout and the shadergen
# build and cache

set(SHADERGEN_SOURCES
    hlsl_texture_class.cpp
    hlsl_texture_fetch.cpp
    hlsl_texture_host.cpp
    hlsl_texture_lod.cpp
    hlsl_texture_tap.cpp
    hlsl_translator.cpp
    hlsl_translator_alu.cpp
    hlsl_translator_flow.cpp
    hlsl_translator_texture.cpp
    hlsl_translator_vertex.cpp
    shader_binding_layout.cpp
    shadergen_layout.cpp
    shadergen_build.cpp
    shadergen_cache.cpp
    shadergen_shared.cpp
    shadergen_run.cpp
    manifest_shaders.cpp
    dxc_tool.cpp
    metal_tool.cpp
    run_process.cpp
)

# The text of the reference shader header that is not generated is read from
# rexglue_shader_arithmetic.hlsli, rexglue_shader_texture.hlsli and
# rexglue_shader_exact_texture.hlsli and written into raw string literals that
# shader_binding_layout.cpp includes.
foreach (reference_part arithmetic texture exact_texture xd3d)
  set(REFERENCE_PART_FILE "${CMAKE_CURRENT_SOURCE_DIR}/rexglue_shader_${reference_part}.hlsli")
  set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${REFERENCE_PART_FILE}"
  )
  file(READ "${REFERENCE_PART_FILE}" REXGLUE_REFERENCE_SHADER_PART)
  configure_file(
    reference_shader_part.inc.in
    "${CMAKE_CURRENT_BINARY_DIR}/generated/reference_shader_${reference_part}.inc" @ONLY
  )
endforeach ()

add_library(rexshadergen-objects OBJECT ${SHADERGEN_SOURCES})
set_target_properties(rexshadergen-objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
add_library(rexshadergen STATIC $<TARGET_OBJECTS:rexshadergen-objects>)
add_library(rex::shadergen ALIAS rexshadergen)

foreach (shadergen_target rexshadergen-objects rexshadergen)
  target_include_directories(
    ${shadergen_target} PUBLIC $<BUILD_INTERFACE:${REXGLUE_ROOT}/src>
                               $<BUILD_INTERFACE:${REXGLUE_ROOT}/include>
  )
  target_include_directories(
    ${shadergen_target} SYSTEM PRIVATE $<TARGET_PROPERTY:smolv,INTERFACE_INCLUDE_DIRECTORIES>
  )
endforeach ()

target_include_directories(rexshadergen-objects PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)

target_link_libraries(
  rexshadergen-objects
  PUBLIC rexxenos
  PRIVATE tomlplusplus zstd-compress
)
target_link_libraries(
  rexshadergen
  PUBLIC rexxenos
  PRIVATE tomlplusplus zstd-compress
)
