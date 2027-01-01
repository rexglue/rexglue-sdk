# rexgpu-xd3d, the XD3D renderer and its driver module

set(REXGPU_XD3D_SOURCES
    host_device.cpp
    command_list.cpp
    frame_ring.cpp
    render_device.cpp
    module.cpp
    format.cpp
    texture.cpp
    resolve.cpp
    texture_file.cpp
    buffer.cpp
    state.cpp
    draw.cpp
    constant_buffer.cpp
    shader.cpp
    pipeline.cpp
    query.cpp
    present.cpp
    overlay.cpp
    fullscreen.cpp
    ../vulkan_moltenvk.cpp
)

set(REXGPU_XD3D_SHADERS
    shaders/fullscreen.vs=kFullscreenVS
    shaders/copy_color.ps=kCopyColorPS
    shaders/copy_depth.ps=kCopyDepthPS
    shaders/resolve_color.ps=kResolveColorPS
    shaders/resolve_depth.ps=kResolveDepthPS
    shaders/present.ps=kPresentPS
    shaders/overlay.vs=kOverlayVS
    shaders/overlay.ps=kOverlayPS
)

rexglue_add_shaders(
  rexgpu-xd3d-spirv
  FORMAT SPIRV
  SHADERS ${REXGPU_XD3D_SHADERS}
)

add_library(rexgpu-xd3d SHARED ${REXGPU_XD3D_SOURCES})
rexglue_link_host_allocator(rexgpu-xd3d)
add_library(rex::gpu-xd3d ALIAS rexgpu-xd3d)
set_target_properties(
  rexgpu-xd3d
  PROPERTIES EXPORT_NAME gpu-xd3d
             CXX_VISIBILITY_PRESET hidden
             VISIBILITY_INLINES_HIDDEN ON
)
rexglue_add_version_resource(rexgpu-xd3d DESCRIPTION "ReXGlue XD3D renderer")
rex_target_headers(rexgpu-xd3d FILES gpu/xd3d.h)
if (APPLE)
  set_property(
    TARGET rexgpu-xd3d
    APPEND
    PROPERTY BUILD_RPATH "@loader_path/vulkan/lib" "@executable_path/vulkan/lib"
             "@executable_path/../Resources/vulkan/lib"
  )
  set_property(
    TARGET rexgpu-xd3d
    APPEND
    PROPERTY INSTALL_RPATH "@loader_path/vulkan/lib" "@executable_path/vulkan/lib"
             "@executable_path/../Resources/vulkan/lib"
  )
endif ()
target_compile_definitions(rexgpu-xd3d PRIVATE REX_BUILDING_GPU_XD3D)
target_include_directories(
  rexgpu-xd3d PRIVATE ${REXGLUE_ROOT}/src ${PROJECT_BINARY_DIR}/include ${REXGLUE_ROOT}
)
rex_target_pch(rexgpu-xd3d)
target_link_libraries(
  rexgpu-xd3d
  PUBLIC rexkernel rexbase
  PRIVATE rexxenos NRI rex-vulkan-headers xxHash::xxhash rexgpu-xd3d-spirv
)
if (WIN32)
  target_link_libraries(rexgpu-xd3d PRIVATE dxgi dxguid)
endif ()
if (REXGLUE_GPU_METAL)
  # One Metal library with a function for each shader, as an array in a header.
  set(_metal_dir "${PROJECT_BINARY_DIR}/generated/gpu/xd3d/shaders/metal")
  set(_metal_source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/xd3d.metal")
  add_custom_command(
    OUTPUT "${_metal_dir}/xd3d_metallib.h"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${_metal_dir}"
    COMMAND xcrun -sdk macosx metal -std=metal4.0 -mmacosx-version-min=26.0 -c "${_metal_source}" -o
            "${_metal_dir}/xd3d.air"
    COMMAND xcrun -sdk macosx metallib "${_metal_dir}/xd3d.air" -o "${_metal_dir}/xd3d.metallib"
    COMMAND xxd -i -n kLibrary "${_metal_dir}/xd3d.metallib" "${_metal_dir}/xd3d_metallib.h"
    DEPENDS "${_metal_source}"
    COMMENT "Compiling the Metal shaders of the XD3D renderer"
    VERBATIM
  )
  add_custom_target(
    rexgpu-xd3d-metal
    DEPENDS "${_metal_dir}/xd3d_metallib.h"
    COMMENT "The Metal shaders of the XD3D renderer"
  )
  add_dependencies(rexgpu-xd3d rexgpu-xd3d-metal)
  target_compile_definitions(rexgpu-xd3d PRIVATE REX_XD3D_METAL=1)
  target_include_directories(rexgpu-xd3d PRIVATE "${PROJECT_BINARY_DIR}/generated")
endif ()
if (REXGLUE_GPU_D3D12)
  rexglue_add_shaders(
    rexgpu-xd3d-dxbc
    FORMAT DXBC
    SHADERS ${REXGPU_XD3D_SHADERS}
  )
  target_link_libraries(rexgpu-xd3d PRIVATE rexgpu-xd3d-dxbc d3d12)
endif ()
if (UNIX
    AND NOT APPLE
    AND NOT REXGLUE_ENABLE_TSAN
    AND NOT REXGLUE_ENABLE_SANITIZERS
)
  target_link_options(rexgpu-xd3d PRIVATE -Wl,--no-undefined)
endif ()
_rexglue_set_module_properties(rexgpu-xd3d REQUIRES_MODULES rexgpu rexui)
