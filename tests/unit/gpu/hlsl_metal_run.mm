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

#include <cstdint>
#include <cstring>
#include <span>
#include <string>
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

MTLVertexFormat GetFloatFormat(uint32_t component_count) {
  switch (component_count) {
    case 1:
      return MTLVertexFormatFloat;
    case 2:
      return MTLVertexFormatFloat2;
    case 3:
      return MTLVertexFormatFloat3;
    default:
      return MTLVertexFormatFloat4;
  }
}

}  // namespace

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
    id<MTLFunction> pixel_function =
        LoadFunction(device, run.pixel_library, run.pixel_entry, result.error);
    if (!pixel_function) {
      return result;
    }

    MTLRenderPipelineDescriptor* pipeline_descriptor = [[MTLRenderPipelineDescriptor alloc] init];
    pipeline_descriptor.vertexFunction = vertex_function;
    pipeline_descriptor.fragmentFunction = pixel_function;
    pipeline_descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
    pipeline_descriptor.inputPrimitiveTopology =
        run.is_triangle_list ? MTLPrimitiveTopologyClassTriangle : MTLPrimitiveTopologyClassPoint;
    MTLVertexDescriptor* vertex_descriptor = [MTLVertexDescriptor vertexDescriptor];
    for (size_t i = 0; i < run.streams.size(); ++i) {
      const MetalVertexStream& stream = run.streams[i];
      const NSUInteger buffer_index = kLastBufferIndex - i;
      vertex_descriptor.attributes[stream.location].format = GetFloatFormat(stream.component_count);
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

    MTLTextureDescriptor* target_descriptor =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float
                                                           width:run.width
                                                          height:run.height
                                                       mipmapped:NO];
    target_descriptor.usage = MTLTextureUsageRenderTarget;
    target_descriptor.storageMode = MTLStorageModePrivate;
    id<MTLTexture> target = [device newTextureWithDescriptor:target_descriptor];
    const NSUInteger row_bytes = NSUInteger{16} * run.width;
    id<MTLBuffer> read_back = [device newBufferWithLength:row_bytes * run.height
                                                  options:MTLResourceStorageModeShared];
    if (!constants || !target || !read_back) {
      result.error = "the device made no buffer or no target";
      return result;
    }

    MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor =
        MTLClearColorMake(run.clear_value, run.clear_value, run.clear_value, run.clear_value);

    id<MTLCommandQueue> queue = [device newCommandQueue];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setCullMode:MTLCullModeNone];
    // The shaders load the constants by address, so no binding tells Metal that they read them.
    [encoder useResource:constants
                   usage:MTLResourceUsageRead
                  stages:MTLRenderStageVertex | MTLRenderStageFragment];
    uint64_t constants_address = 0;
    if (@available(macOS 13.0, iOS 16.0, *)) {
      constants_address = constants.gpuAddress;
    }
    for (size_t i = 0; i < run.draws.size(); ++i) {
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
      [encoder drawPrimitives:run.is_triangle_list ? MTLPrimitiveTypeTriangle
                                                   : MTLPrimitiveTypePoint
                  vertexStart:0
                  vertexCount:run.draws[i].vertex_count];
    }
    [encoder endEncoding];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:target
                     sourceSlice:0
                     sourceLevel:0
                    sourceOrigin:MTLOriginMake(0, 0, 0)
                      sourceSize:MTLSizeMake(run.width, run.height, 1)
                        toBuffer:read_back
               destinationOffset:0
          destinationBytesPerRow:row_bytes
        destinationBytesPerImage:row_bytes * run.height];
    [blit endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) {
      result.error = "the commands failed, " + Describe(commands.error);
      return result;
    }
    result.pixels.resize(size_t{4} * run.width * run.height);
    std::memcpy(result.pixels.data(), read_back.contents,
                result.pixels.size() * sizeof(float));
  }
  return result;
}

}  // namespace rex::test
