/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Rien Gupta, 2026 - Ported texture upload blit shader
 */

// vulkan_spirv/texture_upload_blit_64bpb_cs.h is built with
// glslangValidator <this file> -DXESL_LANGUAGE_GLSL=1 -S comp -o a.spv -V
// spirv-opt -O a.spv -o b.spv
// spirv-remap --do-everything -i b.spv -o <dir>

// One texel per host block, so colour and block-compressed textures share it. An image copy then
// moves the staging image into the texture. Levels are stacked down the staging image, and Z is
// the array layer.

#version 450

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

// UploadBlitConstants in pipeline/texture/upload_blit.h.
layout(push_constant) uniform XeUploadBlitConstants {
  uint xe_upload_blit_offset_blocks;
  uint xe_upload_blit_pitch_blocks;
  uint xe_upload_blit_slice_blocks;
  uint xe_upload_blit_dest_offset_y;
  uvec2 xe_upload_blit_size_blocks;
};

layout(set = 0, binding = 0, std430) readonly buffer XeUploadBlitSource {
  uvec2 xe_upload_blit_source[];
};

layout(set = 0, binding = 1, rgba16ui) uniform writeonly uimage2DArray xe_upload_blit_dest;

void main() {
  uvec3 block = gl_GlobalInvocationID;
  if (any(greaterThanEqual(block.xy, xe_upload_blit_size_blocks))) {
    return;
  }
  uvec2 value = xe_upload_blit_source[xe_upload_blit_offset_blocks +
                                     xe_upload_blit_slice_blocks * block.z +
                                     xe_upload_blit_pitch_blocks * block.y + block.x];
  // rg32ui needs StorageImageExtendedFormats, so the 8 bytes go as four 16-bit
  // components in the same order.
  imageStore(xe_upload_blit_dest,
             ivec3(block.x, xe_upload_blit_dest_offset_y + block.y, block.z),
             uvec4(value.x & 0xFFFFu, value.x >> 16u, value.y & 0xFFFFu, value.y >> 16u));
}
