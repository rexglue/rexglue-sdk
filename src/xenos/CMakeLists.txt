# rexxenos
add_library(
  rexxenos STATIC
  format.cpp
  register.cpp
  register_file.cpp
  shader_cache.cpp
  shader_codec.cpp
  ucode.cpp
  texture_info.cpp
  texture_info_format.cpp
  texture_extent.cpp
  texture_layout.cpp
  texture_conversion.cpp
  shader/hlsl_translator.cpp
  shader/hlsl_translator_alu.cpp
  shader/hlsl_translator_fetch.cpp
  shader/hlsl_translator_flow.cpp
  shader/shader.cpp
  shader/shader_binding_layout.cpp
  shader/shader_container.cpp
  shader/interpreter.cpp
  shader/translator.cpp
  shader/translator_disasm.cpp
)
add_library(rex::xenos ALIAS rexxenos)
rex_target_headers(rexxenos DIRS xenos)
set_target_properties(
  rexxenos
  PROPERTIES EXPORT_NAME xenos
             CXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
             POSITION_INDEPENDENT_CODE ON
)
target_include_directories(
  rexxenos PRIVATE ${PROJECT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/src ${PROJECT_SOURCE_DIR}/thirdparty
)
target_include_directories(
  rexxenos SYSTEM PRIVATE $<TARGET_PROPERTY:smolv,INTERFACE_INCLUDE_DIRECTORIES>
)
set_source_files_properties(
  shader_codec.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS -w
)
rex_target_pch(rexxenos)
target_link_libraries(
  rexxenos
  PUBLIC rexbase
  PRIVATE $<BUILD_INTERFACE:xxHash::xxhash>
)
