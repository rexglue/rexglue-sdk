// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/texture_load_8bpb_scaled.cs.xesl
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#define XE_TEXTURE_LOAD_SCALED 1
#define XE_BYTES_PER_BLOCK_LOG2 0u
#define XE_TEXTURE_LOAD_HALF_VECTORS
#define XE_CONVERT(blocks) (blocks)
#include "texture_load_direct.hlsli"
