# Shader tool library. It holds the HLSL translator, the binding layout and the shadergen
# build and cache

set(SHADERGEN_SOURCES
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
    run_process.cpp
)

# The reference shader header is read from rexglue_shader.hlsli and written into a raw string
# literal that shader_binding_layout.cpp includes.
set(REFERENCE_SHADER_HEADER_FILE "${CMAKE_CURRENT_SOURCE_DIR}/rexglue_shader.hlsli")
set_property(
  DIRECTORY
  APPEND
  PROPERTY CMAKE_CONFIGURE_DEPENDS "${REFERENCE_SHADER_HEADER_FILE}"
)
file(READ "${REFERENCE_SHADER_HEADER_FILE}" REXGLUE_REFERENCE_SHADER_HEADER)
configure_file(
  reference_shader_header.inc.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/reference_shader_header.inc" @ONLY
)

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
