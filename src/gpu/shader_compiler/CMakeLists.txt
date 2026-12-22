# The GLSL compiler of the SDK build. cmake/rexglue_shaders.cmake configures this project for the
# build machine, so it is no part of the SDK project.
cmake_minimum_required(VERSION 3.25)
project(shader_compiler LANGUAGES C CXX)

add_executable(shader_compiler main.cpp)
target_compile_features(shader_compiler PRIVATE cxx_std_17)
# The generator expression keeps a multi-config generator from adding a folder per configuration.
set_target_properties(
  shader_compiler PROPERTIES RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/bin>"
)

add_compile_options(-w)
set(BUILD_SHARED_LIBS OFF)
set(ENABLE_GLSLANG_BINARIES OFF)
set(ENABLE_HLSL OFF)
set(ENABLE_OPT OFF)
add_subdirectory(../../../thirdparty/glslang glslang EXCLUDE_FROM_ALL)
target_link_libraries(
  shader_compiler PRIVATE glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits
)
