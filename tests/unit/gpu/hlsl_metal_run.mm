/**
 * @file        tests/unit/gpu/hlsl_metal_run.mm
 * @brief       Draws with the Metal libraries of a test on the Metal device of the machine
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "hlsl_metal_run.h"

namespace rex::test {

namespace {

/** The highest buffer index of a stage. Vertex buffers count down from it. */
constexpr NSUInteger kLastBufferIndex = 30;

/** The three addresses the reference header reads its constants from. */
struct Addresses {
  uint64_t vertex_constants = 0;
  uint64_t pixel_constants = 0;
  uint64_t shared_constants = 0;
};

std::string Describe(NSError* error) {
  return error ? std::string([[error localizedDescription] UTF8String]) : std::string("no error");
}

id<MTLFunction> LoadFunction(id<MTLDevice> device, std::span<const uint8_t> bytes,
                             const std::string& entry, std::string& error) {
  dispatch_data_t data = dispatch_data_create(bytes.data(), bytes.size(), nullptr,
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  NSError* library_error = nil;
  id<MTLLibrary> library = [device newLibraryWithData:data error:&library_error];
  if (!library) {
    error = "the device refused a library, " + Describe(library_error);
    return nil;
  }
  id<MTLFunction> function =
      [library newFunctionWithName:[NSString stringWithUTF8String:entry.c_str()]];
  if (!function) {
    error = "a library has no function " + entry;
  }
  return function;
}

MTLPixelFormat GetPixelFormat(MetalTextureFormat format) {
  switch (format) {
    case MetalTextureFormat::kR8Uint:
      return MTLPixelFormatR8Uint;
    case MetalTextureFormat::kR16Uint:
      return MTLPixelFormatR16Uint;
    case MetalTextureFormat::kR32Uint:
      return MTLPixelFormatR32Uint;
    case MetalTextureFormat::kRG32Uint:
      return MTLPixelFormatRG32Uint;
    case MetalTextureFormat::kRGBA32Uint:
      return MTLPixelFormatRGBA32Uint;
    case MetalTextureFormat::kRGBA8Uint:
      return MTLPixelFormatRGBA8Uint;
    case MetalTextureFormat::kRGBA8Unorm:
      return MTLPixelFormatRGBA8Unorm;
    case MetalTextureFormat::kRGBA8Snorm:
      return MTLPixelFormatRGBA8Snorm;
    case MetalTextureFormat::kB5G6R5Unorm:
      return MTLPixelFormatB5G6R5Unorm;
    case MetalTextureFormat::kRGBA16Float:
      return MTLPixelFormatRGBA16Float;
    case MetalTextureFormat::kR32Float:
      return MTLPixelFormatR32Float;
  }
  return MTLPixelFormatInvalid;
}

MTLTextureSwizzle GetSwizzle(uint8_t component) {
  static constexpr MTLTextureSwizzle kSwizzles[] = {
      MTLTextureSwizzleRed,   MTLTextureSwizzleGreen, MTLTextureSwizzleBlue,
      MTLTextureSwizzleAlpha, MTLTextureSwizzleZero,  MTLTextureSwizzleOne};
  return kSwizzles[component];
}

MTLSamplerAddressMode GetAddressMode(MetalAddressMode mode) {
  switch (mode) {
    case MetalAddressMode::kRepeat:
      return MTLSamplerAddressModeRepeat;
    case MetalAddressMode::kMirrorRepeat:
      return MTLSamplerAddressModeMirrorRepeat;
    case MetalAddressMode::kClampToEdge:
      return MTLSamplerAddressModeClampToEdge;
    case MetalAddressMode::kMirrorClampToEdge:
      return MTLSamplerAddressModeMirrorClampToEdge;
    case MetalAddressMode::kClampToBorder:
      return MTLSamplerAddressModeClampToBorderColor;
  }
  return MTLSamplerAddressModeClampToEdge;
}

/** The textures, the samplers and the heap buffers of a run. */
struct Heaps {
  std::vector<id<MTLTexture>> views;
  std::vector<id<MTLSamplerState>> samplers;
  /** A buffer index and the buffer that both stages read there. */
  std::vector<std::pair<NSUInteger, id<MTLBuffer>>> buffers;
};

/** Creates a texture with the bytes of its subresources and returns the view of the heaps. */
id<MTLTexture> CreateView(id<MTLDevice> device, const MetalTexture& texture, std::string& error) {
  const bool is_3d = texture.view_dimension == HLSLViewDimension::k3D;
  const bool is_cube = texture.view_dimension == HLSLViewDimension::kCube;
  const uint32_t layer_count = is_3d ? 1 : texture.depth_or_array_size;
  const bool is_array = !is_cube && !is_3d &&
                        (layer_count > 1 || texture.view_dimension == HLSLViewDimension::k2DArray);
  MTLTextureDescriptor* descriptor = [[MTLTextureDescriptor alloc] init];
  descriptor.textureType = is_3d      ? MTLTextureType3D
                           : is_cube  ? MTLTextureTypeCube
                           : is_array ? MTLTextureType2DArray
                                      : MTLTextureType2D;
  descriptor.pixelFormat = GetPixelFormat(texture.format);
  descriptor.width = texture.width;
  descriptor.height = texture.height;
  descriptor.depth = is_3d ? texture.depth_or_array_size : 1;
  descriptor.arrayLength = is_array ? layer_count : 1;
  descriptor.mipmapLevelCount = texture.mip_count;
  descriptor.usage = MTLTextureUsageShaderRead;
  descriptor.storageMode = MTLStorageModeShared;
  id<MTLTexture> resource = [device newTextureWithDescriptor:descriptor];
  if (!resource) {
    error = "the device made no texture";
    return nil;
  }
  for (uint32_t layer = 0; layer < layer_count; ++layer) {
    for (uint32_t mip = 0; mip < texture.mip_count; ++mip) {
      const NSUInteger width = std::max(texture.width >> mip, uint32_t{1});
      const NSUInteger height = std::max(texture.height >> mip, uint32_t{1});
      const NSUInteger depth =
          is_3d ? std::max(texture.depth_or_array_size >> mip, uint32_t{1}) : 1;
      const NSUInteger row_bytes = width * texture.texel_size;
      [resource replaceRegion:MTLRegionMake3D(0, 0, 0, width, height, depth)
                  mipmapLevel:mip
                        slice:layer
                    withBytes:texture.subresources[size_t{layer} * texture.mip_count + mip].data()
                  bytesPerRow:row_bytes
                bytesPerImage:row_bytes * height];
    }
  }
  MTLTextureType view_type = MTLTextureType2D;
  NSUInteger slice_count = 1;
  switch (texture.view_dimension) {
    case HLSLViewDimension::k2D:
      break;
    case HLSLViewDimension::k2DArray:
      view_type = MTLTextureType2DArray;
      slice_count = layer_count;
      break;
    case HLSLViewDimension::k3D:
      view_type = MTLTextureType3D;
      break;
    case HLSLViewDimension::kCube:
      view_type = MTLTextureTypeCube;
      slice_count = 6;
      break;
  }
  const MTLTextureSwizzleChannels swizzle =
      MTLTextureSwizzleChannelsMake(GetSwizzle(texture.swizzle[0]), GetSwizzle(texture.swizzle[1]),
                                    GetSwizzle(texture.swizzle[2]), GetSwizzle(texture.swizzle[3]));
  id<MTLTexture> view = [resource newTextureViewWithPixelFormat:descriptor.pixelFormat
                                                    textureType:view_type
                                                         levels:NSMakeRange(0, texture.view_mip_count)
                                                         slices:NSMakeRange(0, slice_count)
                                                        swizzle:swizzle];
  if (!view) {
    error = "the device made no texture view";
  }
  return view;
}

id<MTLSamplerState> CreateSampler(id<MTLDevice> device, const MetalSampler& sampler) {
  MTLSamplerDescriptor* descriptor = [[MTLSamplerDescriptor alloc] init];
  descriptor.magFilter =
      sampler.mag_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  descriptor.minFilter =
      sampler.min_linear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
  descriptor.mipFilter = sampler.mip_linear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
  descriptor.sAddressMode = GetAddressMode(sampler.address_modes[0]);
  descriptor.tAddressMode = GetAddressMode(sampler.address_modes[1]);
  descriptor.rAddressMode = GetAddressMode(sampler.address_modes[2]);
  descriptor.maxAnisotropy = sampler.max_anisotropy;
  descriptor.lodMinClamp = sampler.lod_min;
  descriptor.lodMaxClamp = sampler.lod_max;
  switch (sampler.border_color) {
    case MetalBorderColor::kTransparentBlack:
      descriptor.borderColor = MTLSamplerBorderColorTransparentBlack;
      break;
    case MetalBorderColor::kOpaqueBlack:
      descriptor.borderColor = MTLSamplerBorderColorOpaqueBlack;
      break;
    case MetalBorderColor::kOpaqueWhite:
      descriptor.borderColor = MTLSamplerBorderColorOpaqueWhite;
      break;
  }
  // A heap holds the sampler by its resource id.
  descriptor.supportArgumentBuffers = YES;
  return [device newSamplerStateWithDescriptor:descriptor];
}

/**
 * Creates the textures and the samplers of a run, and one buffer for each heap with the resource
 * id of every view and sampler at its descriptor index.
 */
bool CreateHeaps(id<MTLDevice> device, const MetalDrawRun& run, Heaps& heaps, std::string& error)
    API_AVAILABLE(macos(13.0), ios(16.0)) {
  // A buffer has the size of the array that the reference header declares for its heap.
  const size_t view_count = run.heaps.texture_count;
  const size_t sampler_count = run.heaps.sampler_count;
  for (const MetalTexture& texture : run.textures) {
    if (texture.descriptor_index >= view_count) {
      error = "a texture is beyond the end of its heap";
      return false;
    }
  }
  for (const MetalSampler& sampler : run.samplers) {
    if (sampler.descriptor_index >= sampler_count) {
      error = "a sampler is beyond the end of the sampler heap";
      return false;
    }
  }
  const auto add_heap = [&](uint32_t index, size_t count) -> MTLResourceID* {
    id<MTLBuffer> buffer = [device newBufferWithLength:sizeof(MTLResourceID) * count
                                               options:MTLResourceStorageModeShared];
    if (!buffer) {
      return nullptr;
    }
    std::memset(buffer.contents, 0, buffer.length);
    heaps.buffers.emplace_back(index, buffer);
    return static_cast<MTLResourceID*>(buffer.contents);
  };
  MTLResourceID* const texture_2d = add_heap(run.heaps.texture_2d, view_count);
  MTLResourceID* const texture_3d = add_heap(run.heaps.texture_3d, view_count);
  MTLResourceID* const texture_cube = add_heap(run.heaps.texture_cube, view_count);
  MTLResourceID* const texture_2d_array = add_heap(run.heaps.texture_2d_array, view_count);
  MTLResourceID* const sampler_heap = add_heap(run.heaps.sampler, sampler_count);
  MTLResourceID* const exact_2d = add_heap(run.heaps.exact_texture_2d, view_count);
  MTLResourceID* const exact_3d = add_heap(run.heaps.exact_texture_3d, view_count);
  MTLResourceID* const exact_cube = add_heap(run.heaps.exact_texture_cube, view_count);
  MTLResourceID* const exact_2d_array = add_heap(run.heaps.exact_texture_2d_array, view_count);
  if (heaps.buffers.size() != 9) {
    error = "the device made no heap buffer";
    return false;
  }
  for (const MetalTexture& texture : run.textures) {
    id<MTLTexture> view = CreateView(device, texture, error);
    if (!view) {
      return false;
    }
    heaps.views.push_back(view);
    const MTLResourceID resource = view.gpuResourceID;
    switch (texture.view_dimension) {
      case HLSLViewDimension::k2D:
        (texture.is_float ? texture_2d : exact_2d)[texture.descriptor_index] = resource;
        break;
      case HLSLViewDimension::k3D:
        (texture.is_float ? texture_3d : exact_3d)[texture.descriptor_index] = resource;
        break;
      case HLSLViewDimension::k2DArray:
        if (texture.is_float) {
          texture_2d_array[texture.descriptor_index] = resource;
        } else {
          // A cube of the integer heaps is an array of its faces.
          exact_2d_array[texture.descriptor_index] = resource;
          exact_cube[texture.descriptor_index] = resource;
        }
        break;
      case HLSLViewDimension::kCube:
        texture_cube[texture.descriptor_index] = resource;
        break;
    }
  }
  for (const MetalSampler& sampler : run.samplers) {
    id<MTLSamplerState> state = CreateSampler(device, sampler);
    if (!state) {
      error = "the device made no sampler";
      return false;
    }
    heaps.samplers.push_back(state);
    sampler_heap[sampler.descriptor_index] = state.gpuResourceID;
  }
  return true;
}

}  // namespace

std::string GetMetalDeviceName() {
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    return device ? std::string([[device name] UTF8String]) : std::string();
  }
}

MetalFilterPrecision MeasureMetalFilterPrecision() {
  // 65,536 pixels, each with another weight of two texels and of two mip levels.
  static constexpr NSUInteger kWidth = 4096;
  static constexpr NSUInteger kHeight = 16;
  static NSString* const kSource =
      @"#include <metal_stdlib>\n"
       "using namespace metal;\n"
       "struct Corner { float4 position [[position]]; };\n"
       "vertex Corner precisionVertex(uint id [[vertex_id]]) {\n"
       "  float2 corner = float2((id << 1u) & 2u, id & 2u);\n"
       "  Corner result;\n"
       "  result.position = float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
       "  return result;\n"
       "}\n"
       "fragment float4 precisionFragment(Corner corner [[stage_in]],\n"
       "                                  texture2d<float> view [[texture(0)]],\n"
       "                                  sampler state [[sampler(0)]]) {\n"
       "  uint index = uint(corner.position.y) * 4096u + uint(corner.position.x);\n"
       "  float step = (float(index) + 0.5) / 65536.0;\n"
       "  float weight = view.sample(state, float2(0.25 + 0.5 * step, 0.5), level(0.0)).x;\n"
       "  float blend = view.sample(state, float2(0.25, 0.5), level(step)).x;\n"
       "  return float4(weight, blend, 0.0, 1.0);\n"
       "}\n";
  MetalFilterPrecision precision;
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      return precision;
    }
    id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:nil];
    MTLRenderPipelineDescriptor* pipeline_descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    pipeline_descriptor.vertexFunction = [library newFunctionWithName:@"precisionVertex"];
    pipeline_descriptor.fragmentFunction = [library newFunctionWithName:@"precisionFragment"];
    pipeline_descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    id<MTLRenderPipelineState> pipeline =
        library ? [device newRenderPipelineStateWithDescriptor:pipeline_descriptor error:nil] : nil;

    MTLTextureDescriptor* view_descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                           width:2
                                                          height:1
                                                       mipmapped:YES];
    view_descriptor.storageMode = MTLStorageModeShared;
    id<MTLTexture> view = [device newTextureWithDescriptor:view_descriptor];
    // Level 0 holds 0 and 1, and level 1 holds 1.
    static constexpr uint8_t kLevels[2][2] = {{0, 255}, {255, 0}};
    for (NSUInteger level = 0; level < 2; ++level) {
      [view replaceRegion:MTLRegionMake2D(0, 0, 2 >> level, 1)
              mipmapLevel:level
                withBytes:kLevels[level]
              bytesPerRow:2];
    }
    MTLSamplerDescriptor* sampler_descriptor = [[MTLSamplerDescriptor alloc] init];
    sampler_descriptor.minFilter = MTLSamplerMinMagFilterLinear;
    sampler_descriptor.magFilter = MTLSamplerMinMagFilterLinear;
    sampler_descriptor.mipFilter = MTLSamplerMipFilterLinear;
    id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sampler_descriptor];

    MTLTextureDescriptor* target_descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                           width:kWidth
                                                          height:kHeight
                                                       mipmapped:NO];
    target_descriptor.usage = MTLTextureUsageRenderTarget;
    target_descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:target_descriptor];
    const NSUInteger row_bytes = 16 * kWidth;
    id<MTLBuffer> read_back = [device newBufferWithLength:row_bytes * kHeight
                                                  options:MTLResourceStorageModeShared];
    if (!pipeline || !view || !sampler || !target || !read_back) {
      return precision;
    }
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentTexture:view atIndex:0];
    [encoder setFragmentSamplerState:sampler atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:target
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(kWidth, kHeight, 1)
                        toBuffer:read_back
               destinationOffset:0
          destinationBytesPerRow:row_bytes
        destinationBytesPerImage:row_bytes * kHeight];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
      return precision;
    }
    const float* const pixels = static_cast<const float*>(read_back.contents);
    for (size_t component = 0; component < 2; ++component) {
      std::vector<float> values(kWidth * kHeight);
      for (size_t i = 0; i < values.size(); ++i) {
        values[i] = pixels[4 * i + component];
      }
      std::sort(values.begin(), values.end());
      const size_t count = std::unique(values.begin(), values.end()) - values.begin();
      (component ? precision.mip_weight_count : precision.subtexel_weight_count) =
          static_cast<uint32_t>(count);
    }
  }
  return precision;
}

MetalDrawResult RunMetalDraws(const MetalDrawRun& run) {
  MetalDrawResult result;
  @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (!device) {
      result.is_unsupported = true;
      result.error = "the machine has no Metal device";
      return result;
    }
    if (@available(macOS 13.0, iOS 16.0, *)) {
      if (![device supportsFamily:MTLGPUFamilyMetal3]) {
        result.is_unsupported = true;
        result.error = "the Metal device is not a Metal 3 device";
        return result;
      }
    } else {
      result.is_unsupported = true;
      result.error = "the system has no buffer addresses, which need macOS 13";
      return result;
    }
    if (run.streams.size() > kLastBufferIndex - run.address_buffer) {
      result.error = "too many vertex buffers";
      return result;
    }

    id<MTLFunction> vertex_function =
        LoadFunction(device, run.vertex_library, run.vertex_entry, result.error);
    if (!vertex_function) {
      return result;
    }
    const bool is_capture = run.capture_vertex_size != 0;
    id<MTLFunction> pixel_function = nil;
    if (!is_capture) {
      pixel_function = LoadFunction(device, run.pixel_library, run.pixel_entry, result.error);
      if (!pixel_function) {
        return result;
      }
    }

    MTLRenderPipelineDescriptor* pipeline_descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    pipeline_descriptor.vertexFunction = vertex_function;
    pipeline_descriptor.fragmentFunction = pixel_function;
    for (uint32_t i = 0; i < run.color_target_count; ++i) {
      pipeline_descriptor.colorAttachments[i].pixelFormat = MTLPixelFormatRGBA32Float;
    }
    if (run.has_depth) {
      pipeline_descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
    }
    pipeline_descriptor.inputPrimitiveTopology =
        run.is_triangle_list && !is_capture ? MTLPrimitiveTopologyClassTriangle
                                            : MTLPrimitiveTopologyClassPoint;
    pipeline_descriptor.rasterizationEnabled = !is_capture;
    MTLVertexDescriptor* vertex_descriptor = [MTLVertexDescriptor vertexDescriptor];
    for (size_t i = 0; i < run.streams.size(); ++i) {
      const MetalVertexStream& stream = run.streams[i];
      const NSUInteger buffer_index = kLastBufferIndex - i;
      vertex_descriptor.attributes[stream.location].format =
          static_cast<MTLVertexFormat>(stream.format);
      vertex_descriptor.attributes[stream.location].offset = 0;
      vertex_descriptor.attributes[stream.location].bufferIndex = buffer_index;
      vertex_descriptor.layouts[buffer_index].stride = stream.stride;
      vertex_descriptor.layouts[buffer_index].stepFunction = MTLVertexStepFunctionPerVertex;
    }
    if (!run.streams.empty()) {
      pipeline_descriptor.vertexDescriptor = vertex_descriptor;
    }
    NSError* pipeline_error = nil;
    id<MTLRenderPipelineState> pipeline =
        [device newRenderPipelineStateWithDescriptor:pipeline_descriptor error:&pipeline_error];
    if (!pipeline) {
      result.error = "the device refused the pipeline, " + Describe(pipeline_error);
      return result;
    }

    id<MTLBuffer> constants = [device newBufferWithBytes:run.constants.data()
                                                  length:run.constants.size()
                                                 options:MTLResourceStorageModeShared];
    std::vector<id<MTLBuffer>> vertex_buffers;
    for (const MetalVertexStream& stream : run.streams) {
      vertex_buffers.push_back([device newBufferWithBytes:stream.bytes.data()
                                                   length:stream.bytes.size()
                                                  options:MTLResourceStorageModeShared]);
    }

    std::vector<id<MTLBuffer>> addressed_buffers;
    for (const MetalAddressedBuffer& addressed : run.addressed_buffers) {
      id<MTLBuffer> buffer = [device newBufferWithBytes:addressed.words.data()
                                                 length:addressed.words.size_bytes()
                                                options:MTLResourceStorageModeShared];
      if (!constants || !buffer) {
        result.error = "the device made no buffer";
        return result;
      }
      addressed_buffers.push_back(buffer);
      if (@available(macOS 13.0, iOS 16.0, *)) {
        const uint64_t address = buffer.gpuAddress + addressed.offset;
        for (size_t i = 0; i < run.draws.size(); ++i) {
          std::memcpy(static_cast<uint8_t*>(constants.contents) + run.draw_constants_size * i +
                          addressed.address_offset,
                      &address, sizeof(address));
        }
      }
    }
    size_t vertex_count = 0;
    for (const MetalDraw& draw : run.draws) {
      vertex_count += draw.vertex_count;
    }
    const size_t capture_stride = sizeof(uint32_t) * run.capture_vertex_size;
    id<MTLBuffer> captured = nil;
    if (is_capture) {
      captured = [device newBufferWithLength:capture_stride * std::max(vertex_count, size_t{1})
                                     options:MTLResourceStorageModeShared];
      if (!captured) {
        result.error = "the device made no buffer";
        return result;
      }
      std::memset(captured.contents, 0, captured.length);
    }

    Heaps heaps;
    if (@available(macOS 13.0, iOS 16.0, *)) {
      if (!CreateHeaps(device, run, heaps, result.error)) {
        return result;
      }
    }

    // The color targets, and the depth target after them. Each has a buffer that takes its pixels.
    const auto make_target = [&](MTLPixelFormat format) {
      MTLTextureDescriptor* target_descriptor =
          [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                             width:run.width
                                                            height:run.height
                                                         mipmapped:NO];
      target_descriptor.usage = MTLTextureUsageRenderTarget;
      target_descriptor.storageMode = MTLStorageModePrivate;
      return [device newTextureWithDescriptor:target_descriptor];
    };
    std::vector<id<MTLTexture>> targets;
    std::vector<id<MTLBuffer>> read_backs;
    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    for (uint32_t i = 0; i < run.color_target_count + (run.has_depth ? 1 : 0); ++i) {
      const bool is_depth = i == run.color_target_count;
      id<MTLTexture> target =
          make_target(is_depth ? MTLPixelFormatDepth32Float : MTLPixelFormatRGBA32Float);
      id<MTLBuffer> read_back =
          [device newBufferWithLength:NSUInteger{is_depth ? 4u : 16u} * run.width * run.height
                              options:MTLResourceStorageModeShared];
      if (!target || !read_back) {
        result.error = "the device made no target";
        return result;
      }
      targets.push_back(target);
      read_backs.push_back(read_back);
      if (is_depth) {
        pass.depthAttachment.texture = target;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = run.clear_depth;
      } else {
        pass.colorAttachments[i].texture = target;
        pass.colorAttachments[i].loadAction = MTLLoadActionClear;
        pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        pass.colorAttachments[i].clearColor =
            MTLClearColorMake(run.clear_value, run.clear_value, run.clear_value, run.clear_value);
      }
    }
    id<MTLDepthStencilState> depth_state = nil;
    if (run.has_depth) {
      // Every pixel that a draw writes replaces the depth.
      MTLDepthStencilDescriptor* depth_descriptor = [[MTLDepthStencilDescriptor alloc] init];
      depth_descriptor.depthCompareFunction = MTLCompareFunctionAlways;
      depth_descriptor.depthWriteEnabled = YES;
      depth_state = [device newDepthStencilStateWithDescriptor:depth_descriptor];
    }
    if (!constants || (run.has_depth && !depth_state)) {
      result.error = "the device made no buffer or no depth state";
      return result;
    }

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setCullMode:MTLCullModeNone];
    if (depth_state) {
      [encoder setDepthStencilState:depth_state];
    }
    // The shaders load the constants by address, so no binding tells Metal that they read them.
    [encoder useResource:constants
                   usage:MTLResourceUsageRead
                  stages:MTLRenderStageVertex | MTLRenderStageFragment];
    for (id<MTLBuffer> buffer : addressed_buffers) {
      [encoder useResource:buffer usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
    }
    uint64_t constants_address = 0;
    if (@available(macOS 13.0, iOS 16.0, *)) {
      constants_address = constants.gpuAddress;
      // A heap names its views by their resource ids, which tells Metal of no use either.
      for (id<MTLTexture> view : heaps.views) {
        [encoder useResource:view
                       usage:MTLResourceUsageRead
                      stages:MTLRenderStageVertex | MTLRenderStageFragment];
      }
    }
    for (const auto& [index, buffer] : heaps.buffers) {
      [encoder setVertexBuffer:buffer offset:0 atIndex:index];
      [encoder setFragmentBuffer:buffer offset:0 atIndex:index];
    }
    size_t first_captured = 0;
    for (size_t i = 0; i < run.draws.size(); ++i) {
      if (is_capture) {
        [encoder setVertexBuffer:captured
                          offset:capture_stride * first_captured
                         atIndex:run.capture_buffer];
        first_captured += run.draws[i].vertex_count;
      }
      const uint64_t block = constants_address + uint64_t{run.draw_constants_size} * i;
      const Addresses addresses = {block, block + run.stage_constants_size,
                                   block + 2 * uint64_t{run.stage_constants_size}};
      [encoder setVertexBytes:&addresses length:sizeof(addresses) atIndex:run.address_buffer];
      [encoder setFragmentBytes:&addresses length:sizeof(addresses) atIndex:run.address_buffer];
      for (size_t j = 0; j < run.streams.size(); ++j) {
        [encoder setVertexBuffer:vertex_buffers[j]
                          offset:NSUInteger{run.streams[j].stride} * run.draws[i].first_vertex
                         atIndex:kLastBufferIndex - j];
      }
      [encoder drawPrimitives:run.is_triangle_list && !is_capture ? MTLPrimitiveTypeTriangle
                                                                  : MTLPrimitiveTypePoint
                  vertexStart:0
                  vertexCount:run.draws[i].vertex_count];
    }
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    for (size_t i = 0; i < targets.size(); ++i) {
      const NSUInteger row_bytes = read_backs[i].length / run.height;
      [blit copyFromTexture:targets[i]
                       sourceSlice:0
                       sourceLevel:0
                      sourceOrigin:MTLOriginMake(0, 0, 0)
                        sourceSize:MTLSizeMake(run.width, run.height, 1)
                          toBuffer:read_backs[i]
                 destinationOffset:0
            destinationBytesPerRow:row_bytes
          destinationBytesPerImage:row_bytes * run.height];
    }
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
      result.error = "the commands failed, " + Describe(commands.error);
      return result;
    }
    for (size_t i = 0; i < targets.size(); ++i) {
      std::vector<float>& values =
          i == run.color_target_count ? result.depth : result.colors.emplace_back();
      values.resize(read_backs[i].length / sizeof(float));
      std::memcpy(values.data(), read_backs[i].contents, read_backs[i].length);
    }
    if (is_capture) {
      result.captured.resize(vertex_count * run.capture_vertex_size);
      std::memcpy(result.captured.data(), captured.contents, capture_stride * vertex_count);
    }
  }
  return result;
}

}  // namespace rex::test
