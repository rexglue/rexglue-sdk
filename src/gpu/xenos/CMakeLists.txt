# rexgpu-xenos-base, the shared Xenos code, and the null, Vulkan and D3D12 driver modules

set(REXGPU_XENOS_BASE_SOURCES
    sampler_info.cpp
    xenos_graphics_driver_base.cpp
    command_processor.cpp
    draw_extent_estimator.cpp
    draw_state.cpp
    index_conversion.cpp
    primitive_processor.cpp
    pipeline/render_target/cache.cpp
    shared_memory.cpp
    pipeline/texture/cache.cpp
    host/imgui_overlay.cpp
    host/surface.cpp
    host/xenos_presentation.cpp
)

# SPIR-V shader translation
set(REXGPU_XENOS_SPIRV_SOURCES
    pipeline/shader/spirv_builder.cpp
    pipeline/shader/spirv.cpp
    pipeline/shader/spirv_translator.cpp
    pipeline/shader/spirv_translator_alu.cpp
    pipeline/shader/spirv_translator_fetch.cpp
    pipeline/shader/spirv_translator_memexport.cpp
    pipeline/shader/spirv_translator_rb.cpp
    pipeline/render_target/edram_dump_shader.cpp
)

# Vulkan driver
set(REXGPU_XENOS_VULKAN_SOURCES
    vulkan/vulkan_xenos_graphics_driver.cpp
    vulkan/vulkan_xenos_provider.cpp
    vulkan/builtin_geometry_shader.cpp
    vulkan/deferred_command_buffer.cpp
    vulkan/command_processor.cpp
    vulkan/pipeline_cache.cpp
    vulkan/primitive_processor.cpp
    vulkan/render_target_cache.cpp
    vulkan/shader.cpp
    vulkan/shared_memory.cpp
    vulkan/tessellation_glsl.cpp
    vulkan/texture_cache.cpp
)

# D3D12 driver
if (REXGLUE_GPU_D3D12)
  set(REXGPU_XENOS_DXBC_THIRDPARTY_SOURCES ${REXGLUE_ROOT}/thirdparty/dxbc/DXBCChecksum.cpp)

  set(REXGPU_XENOS_DXBC_SOURCES
      pipeline/shader/dxbc.cpp
      pipeline/shader/dxbc_translator.cpp
      pipeline/shader/dxbc_translator_alu.cpp
      pipeline/shader/dxbc_translator_fetch.cpp
      pipeline/shader/dxbc_translator_memexport.cpp
      pipeline/shader/dxbc_translator_om.cpp
      pipeline/render_target/edram_dump_shader_dxbc.cpp
  )

  set(REXGPU_XENOS_D3D12_SOURCES
      d3d12/builtin_geometry_shader.cpp
      d3d12/d3d12_xenos_graphics_driver.cpp
      d3d12/d3d12_xenos_provider.cpp
      d3d12/command_processor.cpp
      d3d12/primitive_processor.cpp
      d3d12/render_target_cache.cpp
      d3d12/shader.cpp
      d3d12/shared_memory.cpp
      d3d12/tessellation.cpp
      d3d12/texture_cache.cpp
      d3d12/deferred_command_list.cpp
      d3d12/pipeline_cache.cpp
  )
endif ()

set(REXGPU_XENOS_HOST_SOURCES host/graphics_upload_buffer_pool.cpp host/fixed_point.cpp
                              host/immediate_drawer.cpp host/presenter.cpp host/renderdoc_api.cpp
)

set(REXGPU_XENOS_HOST_VULKAN_SOURCES
    host/vulkan/linked_type_descriptor_set_allocator.cpp
    host/vulkan/vulkan_moltenvk.cpp
    host/vulkan/single_layout_descriptor_set_pool.cpp
    host/vulkan/ui_sampler.cpp
    host/vulkan/vulkan_device.cpp
    host/vulkan/vulkan_immediate_drawer.cpp
    host/vulkan/vulkan_instance.cpp
    host/vulkan/vulkan_mem_alloc.cpp
    host/vulkan/vulkan_presenter.cpp
    host/vulkan/vulkan_provider.cpp
    host/vulkan/vulkan_submission_tracker.cpp
    host/vulkan/vulkan_upload_buffer_pool.cpp
    host/vulkan/vulkan_objects.cpp
)

list(APPEND REXGPU_XENOS_BASE_SOURCES ${REXGPU_XENOS_HOST_SOURCES})

set(REXGPU_XENOS_VULKAN_ALL ${REXGPU_XENOS_VULKAN_SOURCES} ${REXGPU_XENOS_SPIRV_SOURCES}
                            ${REXGPU_XENOS_HOST_VULKAN_SOURCES}
)

if (REXGLUE_GPU_D3D12)
  set(REXGPU_XENOS_HOST_D3D12_SOURCES
      host/d3d12/d3d12_cpu_descriptor_pool.cpp
      host/d3d12/d3d12_descriptor_heap_pool.cpp
      host/d3d12/d3d12_immediate_drawer.cpp
      host/d3d12/d3d12_presenter.cpp
      host/d3d12/d3d12_provider.cpp
      host/d3d12/d3d12_submission_tracker.cpp
      host/d3d12/d3d12_upload_buffer_pool.cpp
      host/d3d12/d3d12_objects.cpp
  )
  set(REXGPU_XENOS_D3D12_ALL ${REXGPU_XENOS_DXBC_THIRDPARTY_SOURCES} ${REXGPU_XENOS_DXBC_SOURCES}
                             ${REXGPU_XENOS_D3D12_SOURCES} ${REXGPU_XENOS_HOST_D3D12_SOURCES}
  )
endif ()

# Shaders of both drivers, then those of one of them
set(REXGPU_XENOS_SHADERS
    host/shaders/guest_output_bilinear.ps=kGuestOutputBilinearPS
    host/shaders/guest_output_bilinear_dither.ps=kGuestOutputBilinearDitherPS
    host/shaders/guest_output_triangle_strip_rect.vs=kGuestOutputTriangleStripRectVS
    host/shaders/immediate.ps=kImmediatePS
    host/shaders/immediate.vs=kImmediateVS
    shaders/apply_gamma_pwl.cs=kApplyGammaPWLCS
    shaders/apply_gamma_pwl_fxaa_luma.cs=kApplyGammaPWLFXAALumaCS
    shaders/apply_gamma_table.cs=kApplyGammaTableCS
    shaders/apply_gamma_table_fxaa_luma.cs=kApplyGammaTableFXAALumaCS
    shaders/fullscreen_cw.vs=kFullscreenCWVS
    shaders/fxaa.cs=kFXAACS
    shaders/fxaa_extreme.cs=kFXAAExtremeCS
    shaders/host_depth_store_1xmsaa.cs=kHostDepthStore1xMSAACS
    shaders/host_depth_store_2xmsaa.cs=kHostDepthStore2xMSAACS
    shaders/host_depth_store_4xmsaa.cs=kHostDepthStore4xMSAACS
    shaders/passthrough_position_xy.vs=kPassthroughPositionXYVS
    shaders/resolve_clear_32bpp.cs=kResolveClear32BPPCS
    shaders/resolve_clear_32bpp_scaled.cs=kResolveClear32BPPScaledCS
    shaders/resolve_clear_64bpp.cs=kResolveClear64BPPCS
    shaders/resolve_clear_64bpp_scaled.cs=kResolveClear64BPPScaledCS
    shaders/resolve_downscale.cs=kResolveDownscaleCS
    shaders/resolve_fast_32bpp_1x2xmsaa.cs=kResolveFast32BPP1x2xMSAACS
    shaders/resolve_fast_32bpp_1x2xmsaa_scaled.cs=kResolveFast32BPP1x2xMSAAScaledCS
    shaders/resolve_fast_32bpp_4xmsaa.cs=kResolveFast32BPP4xMSAACS
    shaders/resolve_fast_32bpp_4xmsaa_scaled.cs=kResolveFast32BPP4xMSAAScaledCS
    shaders/resolve_fast_64bpp_1x2xmsaa.cs=kResolveFast64BPP1x2xMSAACS
    shaders/resolve_fast_64bpp_1x2xmsaa_scaled.cs=kResolveFast64BPP1x2xMSAAScaledCS
    shaders/resolve_fast_64bpp_4xmsaa.cs=kResolveFast64BPP4xMSAACS
    shaders/resolve_fast_64bpp_4xmsaa_scaled.cs=kResolveFast64BPP4xMSAAScaledCS
    shaders/resolve_full_128bpp.cs=kResolveFull128BPPCS
    shaders/resolve_full_128bpp_scaled.cs=kResolveFull128BPPScaledCS
    shaders/resolve_full_16bpp.cs=kResolveFull16BPPCS
    shaders/resolve_full_16bpp_scaled.cs=kResolveFull16BPPScaledCS
    shaders/resolve_full_32bpp.cs=kResolveFull32BPPCS
    shaders/resolve_full_32bpp_scaled.cs=kResolveFull32BPPScaledCS
    shaders/resolve_full_64bpp.cs=kResolveFull64BPPCS
    shaders/resolve_full_64bpp_scaled.cs=kResolveFull64BPPScaledCS
    shaders/resolve_full_8bpp.cs=kResolveFull8BPPCS
    shaders/resolve_full_8bpp_scaled.cs=kResolveFull8BPPScaledCS
    shaders/texture_load_128bpb.cs=kTextureLoad128BPBCS
    shaders/texture_load_128bpb_scaled.cs=kTextureLoad128BPBScaledCS
    shaders/texture_load_16bpb.cs=kTextureLoad16BPBCS
    shaders/texture_load_16bpb_scaled.cs=kTextureLoad16BPBScaledCS
    shaders/texture_load_1bpp.cs=kTextureLoad1BPPCS
    shaders/texture_load_32_float.cs=kTextureLoad32FloatCS
    shaders/texture_load_32_float_scaled.cs=kTextureLoad32FloatScaledCS
    shaders/texture_load_32bpb.cs=kTextureLoad32BPBCS
    shaders/texture_load_32bpb_scaled.cs=kTextureLoad32BPBScaledCS
    shaders/texture_load_64bpb.cs=kTextureLoad64BPBCS
    shaders/texture_load_64bpb_scaled.cs=kTextureLoad64BPBScaledCS
    shaders/texture_load_8bpb.cs=kTextureLoad8BPBCS
    shaders/texture_load_8bpb_scaled.cs=kTextureLoad8BPBScaledCS
    shaders/texture_load_bgrg8_rgb8.cs=kTextureLoadBGRG8RGB8CS
    shaders/texture_load_blocks.cs=kTextureLoadBlocksCS
    shaders/texture_load_convert_bytes.cs=kTextureLoadConvertBytesCS
    shaders/texture_load_convert_bytes_scaled.cs=kTextureLoadConvertBytesScaledCS
    shaders/texture_load_convert_float.cs=kTextureLoadConvertFloatCS
    shaders/texture_load_convert_float_scaled.cs=kTextureLoadConvertFloatScaledCS
    shaders/texture_load_convert_mpeg_expand.cs=kTextureLoadConvertMPEGExpandCS
    shaders/texture_load_convert_mpeg_expand_scaled.cs=kTextureLoadConvertMPEGExpandScaledCS
    shaders/texture_load_convert_reorder.cs=kTextureLoadConvertReorderCS
    shaders/texture_load_convert_reorder_scaled.cs=kTextureLoadConvertReorderScaledCS
    shaders/texture_load_convert_to_8.cs=kTextureLoadConvertTo8CS
    shaders/texture_load_convert_to_8_scaled.cs=kTextureLoadConvertTo8ScaledCS
    shaders/texture_load_convert_words.cs=kTextureLoadConvertWordsCS
    shaders/texture_load_convert_words_scaled.cs=kTextureLoadConvertWordsScaledCS
    shaders/texture_load_depth_float.cs=kTextureLoadDepthFloatCS
    shaders/texture_load_depth_float_scaled.cs=kTextureLoadDepthFloatScaledCS
    shaders/texture_load_gbgr8_rgb8.cs=kTextureLoadGBGR8RGB8CS
    shaders/texture_load_packed.cs=kTextureLoadPackedCS
    shaders/texture_load_packed_scaled.cs=kTextureLoadPackedScaledCS
)
set(REXGPU_XENOS_D3D12_SHADERS
    shaders/adaptive_line.hs=kAdaptiveLineHS
    shaders/adaptive_quad.hs=kAdaptiveQuadHS
    shaders/adaptive_triangle.hs=kAdaptiveTriangleHS
    shaders/clear_uint2.ps=kClearUInt2PS
    shaders/continuous_line_1cp.hs=kContinuousLine1CPHS
    shaders/continuous_line_2cp.hs=kContinuousLine2CPHS
    shaders/continuous_quad_1cp.hs=kContinuousQuad1CPHS
    shaders/continuous_quad_4cp.hs=kContinuousQuad4CPHS
    shaders/continuous_triangle_1cp.hs=kContinuousTriangle1CPHS
    shaders/continuous_triangle_3cp.hs=kContinuousTriangle3CPHS
    shaders/discrete_line_1cp.hs=kDiscreteLine1CPHS
    shaders/discrete_line_2cp.hs=kDiscreteLine2CPHS
    shaders/discrete_quad_1cp.hs=kDiscreteQuad1CPHS
    shaders/discrete_quad_4cp.hs=kDiscreteQuad4CPHS
    shaders/discrete_triangle_1cp.hs=kDiscreteTriangle1CPHS
    shaders/discrete_triangle_3cp.hs=kDiscreteTriangle3CPHS
    shaders/float24_round.ps=kFloat24RoundPS
    shaders/float24_truncate.ps=kFloat24TruncatePS
    shaders/tessellation_adaptive.vs=kTessellationAdaptiveVS
    shaders/tessellation_indexed.vs=kTessellationIndexedVS
    shaders/texture_load_bgrg8_rgbg8.cs=kTextureLoadBGRG8RGBG8CS
    shaders/texture_load_gbgr8_grgb8.cs=kTextureLoadGBGR8GRGB8CS
)
set(REXGPU_XENOS_VULKAN_SHADERS
    shaders/apply_gamma_pwl_fxaa_luma.ps=kApplyGammaPWLFXAALumaPS
    shaders/apply_gamma_pwl_fxaa_luma_swap_rb.cs=kApplyGammaPWLFXAALumaSwapRBCS
    shaders/apply_gamma_pwl.ps=kApplyGammaPWLPS
    shaders/apply_gamma_pwl_swap_rb.cs=kApplyGammaPWLSwapRBCS
    shaders/apply_gamma_pwl_swap_rb.ps=kApplyGammaPWLSwapRBPS
    shaders/apply_gamma_table_fxaa_luma.ps=kApplyGammaTableFXAALumaPS
    shaders/apply_gamma_table_fxaa_luma_swap_rb.cs=kApplyGammaTableFXAALumaSwapRBCS
    shaders/apply_gamma_table.ps=kApplyGammaTablePS
    shaders/apply_gamma_table_swap_rb.cs=kApplyGammaTableSwapRBCS
    shaders/apply_gamma_table_swap_rb.ps=kApplyGammaTableSwapRBPS
)

set(REXGPU_XENOS_INCLUDE_DIRS ${REXGLUE_ROOT}/src ${PROJECT_BINARY_DIR}/include
                              ${REXGLUE_ROOT}/thirdparty/renderdoc ${REXGLUE_ROOT}
)

set(REXGPU_XENOS_PCH_HEADERS
    <unordered_map>
    <rex/math.h>
    <rex/memory.h>
    <rex/xenos/fetch.h>
    <rex/xenos/format.h>
    <rex/xenos/packet.h>
    <rex/xenos/state.h>
    <rex/xenos/register.h>
    <rex/xenos/ucode.h>
    <xenos/shader/shader.h>
)

# Adds a Xenos driver library exported as rex::<export_name>.
function (rexgpu_xenos_library target export_name description)
  add_library(${target} SHARED ${ARGN})
  rexglue_link_host_allocator(${target})
  add_library(rex::${export_name} ALIAS ${target})
  set_target_properties(
    ${target}
    PROPERTIES EXPORT_NAME ${export_name}
               CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN ON
  )
  rexglue_add_version_resource(${target} DESCRIPTION "${description}")
  target_include_directories(${target} PRIVATE ${REXGPU_XENOS_INCLUDE_DIRS})
  rex_target_pch(${target} ${REXGPU_XENOS_PCH_HEADERS})
  if (UNIX
      AND NOT APPLE
      AND NOT REXGLUE_ENABLE_TSAN
      AND NOT REXGLUE_ENABLE_SANITIZERS
  )
    target_link_options(${target} PRIVATE -Wl,--no-undefined)
  endif ()
endfunction ()

add_library(rexgpu-xenos-base STATIC ${REXGPU_XENOS_BASE_SOURCES})
add_library(rex::gpu-xenos-base ALIAS rexgpu-xenos-base)
set_target_properties(
  rexgpu-xenos-base
  PROPERTIES EXPORT_NAME gpu-xenos-base
             CXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
             POSITION_INDEPENDENT_CODE ON
)
target_compile_definitions(rexgpu-xenos-base PRIVATE REX_BUILDING_GPU_XENOS)
target_include_directories(rexgpu-xenos-base PRIVATE ${REXGPU_XENOS_INCLUDE_DIRS})
target_include_directories(
  rexgpu-xenos-base SYSTEM
  PRIVATE $<TARGET_PROPERTY:SPIRV,INTERFACE_INCLUDE_DIRECTORIES>
          $<TARGET_PROPERTY:rex-vulkan-headers,INTERFACE_INCLUDE_DIRECTORIES>
)
rex_target_pch(rexgpu-xenos-base ${REXGPU_XENOS_PCH_HEADERS})
target_link_libraries(rexgpu-xenos-base PUBLIC rexbase rexxenos rexgpu renderdoc xxHash::xxhash)
if (WIN32)
  target_link_libraries(rexgpu-xenos-base PUBLIC dxgi)
endif ()

rexgpu_xenos_library(
  rexgpu-xenos-null gpu-xenos-null "ReXGlue null Xenos GPU" null/null_xenos_provider.cpp
  null/null_xenos_graphics_driver.cpp null/null_command_processor.cpp
)
target_compile_definitions(rexgpu-xenos-null PRIVATE REX_GPU_XENOS_STATIC)
target_link_libraries(rexgpu-xenos-null PRIVATE rexgpu-xenos-base)
_rexglue_set_module_properties(rexgpu-xenos-null REQUIRES_MODULES rexgpu rexui)

rexglue_add_shaders(
  rexgpu-xenos-spirv
  FORMAT SPIRV
  SHADERS ${REXGPU_XENOS_SHADERS} ${REXGPU_XENOS_VULKAN_SHADERS}
)

rexgpu_xenos_library(
  rexgpu-xenos-vulkan gpu-xenos-vulkan "ReXGlue Xenos GPU emulation on Vulkan"
  ${REXGPU_XENOS_VULKAN_ALL}
)
target_compile_definitions(rexgpu-xenos-vulkan PRIVATE REX_GPU_XENOS_STATIC)
target_link_libraries(
  rexgpu-xenos-vulkan
  PRIVATE rexgpu-xenos-base
          rexgpu-xenos-spirv
          rexgpu
          renderdoc
          xxHash::xxhash
          glslang::SPIRV
          glslang
          rex-vma
          rex-vulkan-headers
)
_rexglue_set_module_properties(rexgpu-xenos-vulkan REQUIRES_MODULES rexgpu rexui)

if (REXGLUE_GPU_D3D12)
  rexglue_add_shaders(
    rexgpu-xenos-dxbc
    FORMAT DXBC
    SHADERS ${REXGPU_XENOS_SHADERS} ${REXGPU_XENOS_D3D12_SHADERS}
  )

  rexgpu_xenos_library(
    rexgpu-xenos-d3d12 gpu-xenos-d3d12 "ReXGlue Xenos GPU emulation on Direct3D 12"
    ${REXGPU_XENOS_D3D12_ALL}
  )
  target_compile_definitions(rexgpu-xenos-d3d12 PRIVATE REX_GPU_XENOS_STATIC)
  target_link_libraries(
    rexgpu-xenos-d3d12
    PRIVATE rexgpu-xenos-base
            rexgpu-xenos-dxbc
            rexgpu
            renderdoc
            xxHash::xxhash
            d3d12
            dxgi
            dxguid
            dxc-headers
  )
  _rexglue_set_module_properties(
    rexgpu-xenos-d3d12 REQUIRES_MODULES rexgpu rexui SUPPORTED_PLATFORMS Windows
  )
  if (REXGPU_XENOS_DXBC_THIRDPARTY_SOURCES)
    set_source_files_properties(
      ${REXGPU_XENOS_DXBC_THIRDPARTY_SOURCES} PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS
                                                                                    -w
    )
  endif ()
endif ()
if (NOT WIN32)
  _rexglue_add_unsupported_module(
    rex::gpu-xenos-d3d12 REQUIRES_MODULES rexgpu rexui SUPPORTED_PLATFORMS Windows
  )
endif ()
