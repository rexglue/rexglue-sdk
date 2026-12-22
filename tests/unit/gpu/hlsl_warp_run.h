/**
 * @file        tests/unit/gpu/hlsl_warp_run.h
 * @brief       Draws with compiled shadergen HLSL on the software Direct3D 12 device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "d3d12_warp_draw.h"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>

#include "dxbc_translate_fixture.h"
#include "gpu/xenos/xenos_settings.h"
#include "hlsl_run.h"
#include "shadergen/shader_binding_layout.h"

namespace rex::test {

/** The elements of one vertex input of the layout, for every vertex of a run. */
struct HLSLVertexInput {
  rex::xenos::ShaderUsage usage = rex::xenos::ShaderUsage::kPosition;
  rex::u8 usage_index = 0;
  /** The size of one element in bytes. */
  rex::u32 stride = 16;
  /** The elements in the host format of the layout entry, one after the other. */
  std::vector<rex::u8> bytes;
};

/** One texture and the view a descriptor index selects. */
struct HLSLTexture {
  /** The index in the descriptor heap that every texture table of the header reads. */
  rex::u32 descriptor_index = 0;
  D3D12_RESOURCE_DIMENSION dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UINT;
  /** The format of the view, or DXGI_FORMAT_UNKNOWN for the format of the texture. */
  DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
  /** One of the 2D, 2D array, 3D and cube view dimensions. */
  D3D12_SRV_DIMENSION view_dimension = D3D12_SRV_DIMENSION_TEXTURE2D;
  rex::u32 width = 1;
  rex::u32 height = 1;
  rex::u32 depth_or_array_size = 1;
  rex::u32 mip_count = 1;
  /**
   * The bytes of every subresource in Direct3D 12 order, which is every mip of layer 0, then every
   * mip of layer 1. Each holds its rows without padding, slice after slice for a 3D texture.
   */
  std::vector<std::vector<rex::u8>> subresources;
};

/** The constants and the vertices of one draw. */
struct HLSLDraw {
  /** The float constants of the vertex stage from register 0. */
  std::vector<Float4> vertex_constants;
  /** The float constants of the pixel stage from register 0. */
  std::vector<Float4> pixel_constants;
  /** The shared block, as HLSLSharedConstants builds it. */
  std::vector<rex::u8> shared_constants;
  /** The first vertex of the draw in the vertex inputs. `SV_VertexID` starts at 0 for it. */
  rex::u32 first_vertex = 0;
  rex::u32 vertex_count = 1;
};

/** The shaders, the resources and the draws of one run. */
struct HLSLRun {
  std::span<const rex::u8> vertex_shader;
  /** Empty for a run that captures the vertex stage. */
  std::span<const rex::u8> pixel_shader;
  D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
  std::vector<HLSLVertexInput> vertex_inputs;
  std::vector<HLSLTexture> textures;
  /** The samplers by descriptor index. */
  std::vector<D3D12_SAMPLER_DESC> samplers;
  std::vector<HLSLDraw> draws;
  /** RunVertices captures the output PSIZE of the vertex shader too. */
  bool capture_point_size = false;
};

/**
 * The software device with the root signature of a shader binding layout. A machine without the
 * device, or with a device below shader model 6.0, fails the test.
 */
class HLSLWARPDevice : public WARPDevice {
 public:
  /** The value of a render target pixel that no draw wrote. */
  static constexpr rex::f32 kClearValue = -12345.0f;

  /** @param layout The layout of every shader the device draws. It must outlive the device. */
  explicit HLSLWARPDevice(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {
    if (!IsAvailable()) {
      FAIL("no software Direct3D 12 device");
    }
    for (rex::u32 model = 0x6F; model >= 0x60; --model) {
      D3D12_FEATURE_DATA_SHADER_MODEL data = {static_cast<D3D_SHADER_MODEL>(model)};
      if (SUCCEEDED(
              device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &data, sizeof(data)))) {
        shader_model_ = static_cast<rex::u32>(data.HighestShaderModel);
        break;
      }
    }
    if (shader_model_ < 0x60) {
      FAIL("the software Direct3D 12 device reports shader model "
           << (shader_model_ >> 4) << "." << (shader_model_ & 0xF)
           << ", and DXIL needs shader model 6.0");
    }
    CreateLayoutRootSignature();
  }

  /** @return The highest shader model of the device, major in the high and minor in the low 4 bits.
   */
  rex::u32 GetShaderModel() const { return shader_model_; }

  /** @return True when the 16 bytes after the tag of a shader container hold a hash. */
  static bool HasContainerHash(std::span<const rex::u8> shader) {
    return shader.size() >= 20 &&
           std::any_of(shader.begin() + 4, shader.begin() + 20, [](rex::u8 b) { return b != 0; });
  }

  /**
   * Draws with a vertex shader and no rasterizer, and captures what the shader writes through
   * stream output. The bits of a captured value are the bits the shader wrote.
   *
   * @param run The shader, the vertex inputs, the textures and the draws.
   * @return For every vertex of every draw, in draw order, the position and then every interpolator
   *     of the layout in layout order. A run that captures the point size adds an entry with it in
   *     component x.
   */
  std::vector<std::vector<Float4>> RunVertices(const HLSLRun& run) {
    using rex::u32;
    std::vector<std::string> names;
    std::vector<D3D12_SO_DECLARATION_ENTRY> entries = {{0, "SV_Position", 0, 0, 4, 0}};
    names.reserve(layout_.interpolators.size());
    for (const rex::xenos::InterpolatorSignature& signature : layout_.interpolators) {
      std::string_view semantic;
      std::string_view stem;
      REQUIRE(rex::xenos::GetUsageNames(signature.usage, semantic, stem));
      names.emplace_back(semantic);
      entries.push_back({0, names.back().c_str(), signature.usage_index, 0, 4, 0});
    }
    const size_t value_count = entries.size() + (run.capture_point_size ? 1 : 0);
    if (run.capture_point_size) {
      // The gap fills the entry to the size of the others.
      entries.push_back({0, "PSIZE", 0, 0, 1, 0});
      entries.push_back({0, nullptr, 0, 0, 3, 0});
    }
    const UINT stride = static_cast<UINT>(sizeof(Float4) * value_count);

    Bound bound;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = MakePipelineDesc(run, bound);
    desc.StreamOutput = {entries.data(), static_cast<UINT>(entries.size()), &stride, 1,
                         D3D12_SO_NO_RASTERIZED_STREAM};
    Begin(run, desc, bound);
    ID3D12GraphicsCommandList* const list = bound.list.Get();

    u32 vertex_count = 0;
    for (const HLSLDraw& draw : run.draws) {
      vertex_count += draw.vertex_count;
    }
    constexpr u32 kOutputOffset = 256;
    const rex::u64 output_size = rex::u64{stride} * (vertex_count + 1);
    ComPtr<ID3D12Resource> zeros =
        CreateBuffer(kOutputOffset, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(zeros->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, kOutputOffset);
    zeros->Unmap(0, nullptr);
    ComPtr<ID3D12Resource> output = CreateBuffer(
        kOutputOffset + output_size, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    ComPtr<ID3D12Resource> readback = CreateBuffer(
        kOutputOffset + output_size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    list->CopyBufferRegion(output.Get(), 0, zeros.Get(), 0, kOutputOffset);
    Transition(list, output.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_STREAM_OUT);
    const D3D12_GPU_VIRTUAL_ADDRESS output_address = output->GetGPUVirtualAddress();
    const D3D12_STREAM_OUTPUT_BUFFER_VIEW output_view = {output_address + kOutputOffset,
                                                         output_size, output_address};
    list->SOSetTargets(0, 1, &output_view);
    Draw(run, bound);
    Transition(list, output.Get(), D3D12_RESOURCE_STATE_STREAM_OUT,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyResource(readback.Get(), output.Get());
    Execute(list);

    REQUIRE(SUCCEEDED(readback->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    rex::u64 written_size = 0;
    std::memcpy(&written_size, mapped, sizeof(written_size));
    REQUIRE(written_size == rex::u64{stride} * vertex_count);
    std::vector<std::vector<Float4>> vertices(vertex_count);
    for (size_t i = 0; i < vertices.size(); ++i) {
      vertices[i].resize(value_count);
      std::memcpy(vertices[i].data(), mapped + kOutputOffset + size_t{stride} * i, stride);
    }
    const D3D12_RANGE written = {};
    readback->Unmap(0, &written);
    return vertices;
  }

  /**
   * Draws every draw into one R32G32B32A32_FLOAT target of width by height pixels.
   *
   * @param run The shaders, the vertex inputs, the textures and the draws.
   * @return The first color output of every pixel, by y and then x. A pixel no draw wrote holds
   *     kClearValue.
   */
  std::vector<Float4> RunPixels(const HLSLRun& run, rex::u32 width, rex::u32 height) {
    using rex::u32;
    REQUIRE(!run.pixel_shader.empty());
    Bound bound;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = MakePipelineDesc(run, bound);
    desc.PS = {run.pixel_shader.data(), run.pixel_shader.size()};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
    Begin(run, desc, bound);
    ID3D12GraphicsCommandList* const list = bound.list.Get();

    D3D12_RESOURCE_DESC target_desc = {};
    target_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    target_desc.Width = width;
    target_desc.Height = height;
    target_desc.DepthOrArraySize = 1;
    target_desc.MipLevels = 1;
    target_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
    target_desc.SampleDesc.Count = 1;
    target_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    ComPtr<ID3D12Resource> target =
        CreateResource(target_desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ComPtr<ID3D12DescriptorHeap> target_views =
        CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    const D3D12_CPU_DESCRIPTOR_HANDLE target_view =
        target_views->GetCPUDescriptorHandleForHeapStart();
    device_->CreateRenderTargetView(target.Get(), nullptr, target_view);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    rex::u64 readback_size = 0;
    device_->GetCopyableFootprints(&target_desc, 0, 1, 0, &footprint, nullptr, nullptr,
                                   &readback_size);
    ComPtr<ID3D12Resource> readback =
        CreateBuffer(readback_size, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    const D3D12_VIEWPORT viewport = {
        0.0f, 0.0f, static_cast<rex::f32>(width), static_cast<rex::f32>(height), 0.0f, 1.0f};
    const D3D12_RECT scissor = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->OMSetRenderTargets(1, &target_view, TRUE, nullptr);
    constexpr rex::f32 kClear[] = {kClearValue, kClearValue, kClearValue, kClearValue};
    list->ClearRenderTargetView(target_view, kClear, 0, nullptr);
    Draw(run, bound);
    Transition(list, target.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION from = {};
    from.pResource = target.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION to = {};
    to.pResource = readback.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    Execute(list);

    std::vector<Float4> pixels(size_t{width} * height);
    const rex::u8* read = nullptr;
    REQUIRE(SUCCEEDED(
        readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<rex::u8**>(&read)))));
    for (u32 y = 0; y < height; ++y) {
      std::memcpy(&pixels[size_t{width} * y],
                  read + footprint.Offset + size_t{footprint.Footprint.RowPitch} * y,
                  sizeof(Float4) * width);
    }
    const D3D12_RANGE written = {};
    readback->Unmap(0, &written);
    return pixels;
  }

 private:
  static constexpr rex::u32 kStageConstantsSize = 4096;
  static constexpr rex::u32 kSharedConstantsSize = 4096;
  static constexpr rex::u32 kDrawConstantsSize = 2 * kStageConstantsSize + kSharedConstantsSize;
  /** The texture tables of the root signature, which all read one descriptor heap. */
  static constexpr rex::u32 kTextureTableCount = 5;

  /** The root parameters, in the order CreateLayoutRootSignature adds them. */
  enum RootParameter : rex::u8 {
    kVertexConstants,
    kPixelConstants,
    kSharedConstants,
    kFirstTextureTable,
    kSamplerTable = kFirstTextureTable + kTextureTableCount,
    kRootParameterCount,
  };

  /** What one run keeps alive until its command list has run. */
  struct Bound {
    std::vector<std::string> semantic_names;
    std::vector<D3D12_INPUT_ELEMENT_DESC> elements;
    ComPtr<ID3D12PipelineState> pipeline;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Resource> constants;
    ComPtr<ID3D12Resource> vertices;
    /** The offset of each vertex input in `vertices`. */
    std::vector<rex::u64> vertex_offsets;
    ComPtr<ID3D12DescriptorHeap> views;
    ComPtr<ID3D12DescriptorHeap> samplers;
    std::vector<ComPtr<ID3D12Resource>> textures;
    std::vector<ComPtr<ID3D12Resource>> uploads;
  };

  /** Reads a register and its space from text such as "b2, space4". */
  static D3D12_ROOT_DESCRIPTOR ParseRegister(std::string_view text) {
    const auto number_after = [&](std::string_view prefix) {
      UINT value = 0;
      const size_t at = text.find(prefix);
      if (at != std::string_view::npos) {
        const char* const first = text.data() + at + prefix.size();
        std::from_chars(first, text.data() + text.size(), value);
      }
      return value;
    };
    return {number_after("b"), number_after("space")};
  }

  /**
   * Creates the root signature of the layout. It holds the constant buffers of the two stages and
   * the shared block, one table for each texture heap of the reference header (spaces 0, 1, 2 and
   * 4) and one for a heap that a test shader declares (space 5), all on one descriptor heap, and
   * the sampler table (space 3).
   */
  void CreateLayoutRootSignature() {
    constexpr UINT kTextureSpaces[kTextureTableCount] = {0, 1, 2, 4, 5};
    constexpr UINT kSamplerSpace = 3;
    D3D12_DESCRIPTOR_RANGE ranges[kTextureTableCount + 1] = {};
    D3D12_ROOT_PARAMETER parameters[kRootParameterCount] = {};
    const std::string_view registers[] = {layout_.vertex_constants.cbuffer_register,
                                          layout_.pixel_constants.cbuffer_register,
                                          layout_.shared_cbuffer_register};
    for (UINT i = 0; i < 3; ++i) {
      parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[i].Descriptor = ParseRegister(registers[i]);
    }
    for (UINT i = 0; i <= kTextureTableCount; ++i) {
      const bool is_texture = i < kTextureTableCount;
      ranges[i] = {
          is_texture ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,
          UINT_MAX, 0, is_texture ? kTextureSpaces[i] : kSamplerSpace, 0};
      parameters[kFirstTextureTable + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[kFirstTextureTable + i].DescriptorTable = {1, &ranges[i]};
    }
    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = kRootParameterCount;
    desc.pParameters = parameters;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT |
                 D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> error;
    const HRESULT serialized = serialize_(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(serialized)) {
      FAIL("the root signature of the layout is not valid, "
           << (error ? std::string(static_cast<const char*>(error->GetBufferPointer()),
                                   error->GetBufferSize())
                     : std::string()));
    }
    REQUIRE(
        SUCCEEDED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&layout_root_signature_))));
  }

  /** Describes the pipeline of a run without its outputs, with the input layout kept in `bound`. */
  D3D12_GRAPHICS_PIPELINE_STATE_DESC MakePipelineDesc(const HLSLRun& run, Bound& bound) {
    bound.semantic_names.reserve(run.vertex_inputs.size());
    for (size_t i = 0; i < run.vertex_inputs.size(); ++i) {
      const HLSLVertexInput& input = run.vertex_inputs[i];
      const rex::xenos::VertexInputBinding* binding =
          layout_.FindVertexInput(0, input.usage, input.usage_index);
      REQUIRE(binding != nullptr);
      std::string_view semantic;
      std::string_view stem;
      REQUIRE(rex::xenos::GetUsageNames(input.usage, semantic, stem));
      bound.semantic_names.emplace_back(semantic);
      bound.elements.push_back(
          {bound.semantic_names.back().c_str(), input.usage_index,
           static_cast<DXGI_FORMAT>(rex::xenos::GetVertexInputDXGIFormat(*binding)),
           static_cast<UINT>(i), 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = GraphicsPipelineDesc();
    desc.pRootSignature = layout_root_signature_.Get();
    desc.VS = {run.vertex_shader.data(), run.vertex_shader.size()};
    desc.SampleMask = UINT_MAX;
    desc.InputLayout = {bound.elements.data(), static_cast<UINT>(bound.elements.size())};
    switch (run.topology) {
      case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        break;
      case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
      case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        break;
      default:
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        break;
    }
    desc.SampleDesc.Count = 1;
    return desc;
  }

  /**
   * Creates the pipeline and the command list of a run, uploads its constants, vertices and
   * textures, and binds everything that is the same for every draw. A pipeline the device refuses
   * fails the test with the result code and with the state of the container hash.
   */
  void Begin(const HLSLRun& run, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, Bound& bound) {
    using rex::u32;
    const HRESULT created =
        device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&bound.pipeline));
    if (FAILED(created)) {
      const bool hashed = HasContainerHash(run.vertex_shader) &&
                          (run.pixel_shader.empty() || HasContainerHash(run.pixel_shader));
      FAIL("the software Direct3D 12 device refused the pipeline with result "
           << std::format("0x{:08X}", static_cast<u32>(created))
           << (hashed ? ", and the DXIL containers hold a validator hash"
                      : ", and a DXIL container holds no validator hash, which a dxc without "
                        "dxil.dll writes"));
    }
    REQUIRE(SUCCEEDED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                      IID_PPV_ARGS(&bound.allocator))));
    REQUIRE(SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                 bound.allocator.Get(), bound.pipeline.Get(),
                                                 IID_PPV_ARGS(&bound.list))));
    ID3D12GraphicsCommandList* const list = bound.list.Get();

    REQUIRE(!run.draws.empty());
    const rex::u64 constants_size = rex::u64{kDrawConstantsSize} * run.draws.size();
    bound.constants =
        CreateBuffer(constants_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(bound.constants->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    std::memset(mapped, 0, constants_size);
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      rex::u8* const block = mapped + size_t{kDrawConstantsSize} * i;
      REQUIRE(sizeof(Float4) * draw.vertex_constants.size() <= kStageConstantsSize);
      REQUIRE(sizeof(Float4) * draw.pixel_constants.size() <= kStageConstantsSize);
      REQUIRE(draw.shared_constants.size() <= kSharedConstantsSize);
      std::memcpy(block, draw.vertex_constants.data(),
                  sizeof(Float4) * draw.vertex_constants.size());
      std::memcpy(block + kStageConstantsSize, draw.pixel_constants.data(),
                  sizeof(Float4) * draw.pixel_constants.size());
      std::memcpy(block + 2 * size_t{kStageConstantsSize}, draw.shared_constants.data(),
                  draw.shared_constants.size());
    }
    bound.constants->Unmap(0, nullptr);

    rex::u64 vertices_size = 0;
    for (const HLSLVertexInput& input : run.vertex_inputs) {
      REQUIRE(input.stride != 0);
      for (const HLSLDraw& draw : run.draws) {
        REQUIRE(rex::u64{input.stride} * (draw.first_vertex + draw.vertex_count) <=
                input.bytes.size());
      }
      bound.vertex_offsets.push_back(vertices_size);
      vertices_size += (input.bytes.size() + 15) / 16 * 16;
    }
    if (vertices_size) {
      bound.vertices =
          CreateBuffer(vertices_size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
      REQUIRE(SUCCEEDED(bound.vertices->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
      for (size_t i = 0; i < run.vertex_inputs.size(); ++i) {
        std::memcpy(mapped + bound.vertex_offsets[i], run.vertex_inputs[i].bytes.data(),
                    run.vertex_inputs[i].bytes.size());
      }
      bound.vertices->Unmap(0, nullptr);
    }

    u32 view_count = 1;
    for (const HLSLTexture& texture : run.textures) {
      view_count = std::max(view_count, texture.descriptor_index + 1);
    }
    bound.views = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view_count, true);
    const u32 view_increment =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE views_start =
        bound.views->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC null_view = {};
    null_view.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_view.Texture2D.MipLevels = 1;
    for (u32 i = 0; i < view_count; ++i) {
      device_->CreateShaderResourceView(nullptr, &null_view,
                                        {views_start.ptr + SIZE_T{view_increment} * i});
    }
    for (const HLSLTexture& texture : run.textures) {
      CreateTextureView(texture, list,
                        {views_start.ptr + SIZE_T{view_increment} * texture.descriptor_index},
                        bound);
    }

    const u32 sampler_count = std::max<u32>(1, static_cast<u32>(run.samplers.size()));
    bound.samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sampler_count, true);
    const u32 sampler_increment =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const D3D12_CPU_DESCRIPTOR_HANDLE samplers_start =
        bound.samplers->GetCPUDescriptorHandleForHeapStart();
    for (u32 i = 0; i < sampler_count; ++i) {
      const D3D12_SAMPLER_DESC point_sampler = {.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
                                                .AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                .AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                .AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                                                .MipLODBias = 0.0f,
                                                .MaxAnisotropy = 1,
                                                .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
                                                .BorderColor = {},
                                                .MinLOD = 0.0f,
                                                .MaxLOD = D3D12_FLOAT32_MAX};
      device_->CreateSampler(i < run.samplers.size() ? &run.samplers[i] : &point_sampler,
                             {samplers_start.ptr + SIZE_T{sampler_increment} * i});
    }

    ID3D12DescriptorHeap* const heaps[] = {bound.views.Get(), bound.samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(layout_root_signature_.Get());
    for (UINT i = 0; i < kTextureTableCount; ++i) {
      list->SetGraphicsRootDescriptorTable(kFirstTextureTable + i,
                                           bound.views->GetGPUDescriptorHandleForHeapStart());
    }
    list->SetGraphicsRootDescriptorTable(kSamplerTable,
                                         bound.samplers->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(run.topology);
  }

  /** Binds the constants and the vertices of every draw and draws it. */
  void Draw(const HLSLRun& run, Bound& bound) {
    ID3D12GraphicsCommandList* const list = bound.list.Get();
    const D3D12_GPU_VIRTUAL_ADDRESS constants = bound.constants->GetGPUVirtualAddress();
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      const D3D12_GPU_VIRTUAL_ADDRESS block = constants + rex::u64{kDrawConstantsSize} * i;
      list->SetGraphicsRootConstantBufferView(kVertexConstants, block);
      list->SetGraphicsRootConstantBufferView(kPixelConstants, block + kStageConstantsSize);
      list->SetGraphicsRootConstantBufferView(kSharedConstants,
                                              block + 2 * rex::u64{kStageConstantsSize});
      std::vector<D3D12_VERTEX_BUFFER_VIEW> views;
      for (size_t j = 0; j < run.vertex_inputs.size(); ++j) {
        const HLSLVertexInput& input = run.vertex_inputs[j];
        const rex::u64 first = rex::u64{input.stride} * draw.first_vertex;
        views.push_back({bound.vertices->GetGPUVirtualAddress() + bound.vertex_offsets[j] + first,
                         static_cast<UINT>(input.bytes.size() - first), input.stride});
      }
      if (!views.empty()) {
        list->IASetVertexBuffers(0, static_cast<UINT>(views.size()), views.data());
      }
      list->DrawInstanced(draw.vertex_count, 1, 0, 0);
    }
  }

  /** Creates a texture, uploads its subresources and writes its view. */
  void CreateTextureView(const HLSLTexture& texture, ID3D12GraphicsCommandList* list,
                         D3D12_CPU_DESCRIPTOR_HANDLE view_handle, Bound& bound) {
    using rex::u32;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = texture.dimension;
    desc.Width = texture.width;
    desc.Height = texture.height;
    desc.DepthOrArraySize = static_cast<UINT16>(texture.depth_or_array_size);
    desc.MipLevels = static_cast<UINT16>(texture.mip_count);
    desc.Format = texture.format;
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> resource =
        CreateResource(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
    const bool is_3d = texture.dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const u32 layer_count = is_3d ? 1 : texture.depth_or_array_size;
    const u32 subresource_count = texture.mip_count * layer_count;
    REQUIRE(texture.subresources.size() == subresource_count);
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints(subresource_count);
    std::vector<UINT> row_counts(subresource_count);
    std::vector<UINT64> row_sizes(subresource_count);
    rex::u64 size = 0;
    device_->GetCopyableFootprints(&desc, 0, subresource_count, 0, footprints.data(),
                                   row_counts.data(), row_sizes.data(), &size);
    ComPtr<ID3D12Resource> upload =
        CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    rex::u8* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, reinterpret_cast<void**>(&mapped))));
    for (u32 subresource = 0; subresource < subresource_count; ++subresource) {
      const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& footprint = footprints[subresource];
      const std::vector<rex::u8>& bytes = texture.subresources[subresource];
      const size_t row_count = size_t{row_counts[subresource]} * footprint.Footprint.Depth;
      REQUIRE(bytes.size() == row_sizes[subresource] * row_count);
      for (size_t row = 0; row < row_count; ++row) {
        std::memcpy(mapped + footprint.Offset + size_t{footprint.Footprint.RowPitch} * row,
                    bytes.data() + row_sizes[subresource] * row, row_sizes[subresource]);
      }
      D3D12_TEXTURE_COPY_LOCATION from = {};
      from.pResource = upload.Get();
      from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      from.PlacedFootprint = footprint;
      D3D12_TEXTURE_COPY_LOCATION to = {};
      to.pResource = resource.Get();
      to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      to.SubresourceIndex = subresource;
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    upload->Unmap(0, nullptr);
    Transition(list, resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = texture.view_format == DXGI_FORMAT_UNKNOWN ? texture.format : texture.view_format;
    view.ViewDimension = texture.view_dimension;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    switch (texture.view_dimension) {
      case D3D12_SRV_DIMENSION_TEXTURE2D:
        view.Texture2D.MipLevels = texture.mip_count;
        break;
      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        view.Texture2DArray.MipLevels = texture.mip_count;
        view.Texture2DArray.ArraySize = layer_count;
        break;
      case D3D12_SRV_DIMENSION_TEXTURE3D:
        view.Texture3D.MipLevels = texture.mip_count;
        break;
      case D3D12_SRV_DIMENSION_TEXTURECUBE:
        view.TextureCube.MipLevels = texture.mip_count;
        break;
      default:
        FAIL("the view dimension of a texture is not 2D, 2D array, 3D or cube");
    }
    device_->CreateShaderResourceView(resource.Get(), &view, view_handle);
    bound.textures.push_back(std::move(resource));
    bound.uploads.push_back(std::move(upload));
  }

  const rex::xenos::ShaderBindingLayout& layout_;
  rex::u32 shader_model_ = 0;
  ComPtr<ID3D12RootSignature> layout_root_signature_;
};

/**
 * Runs the microcode of a pixel shader through the run-time DXBC translator, one draw of one pixel
 * for each entry.
 *
 * @param device The device, which an HLSLWARPDevice is too.
 * @param ucode The microcode words, as shader_test::Program::Words returns them.
 * @param draws The guest state of each draw.
 * @return The first color output of each draw.
 */
inline std::vector<Float4> RunDXBCPixels(WARPDevice& device, std::span<const rex::u32> ucode,
                                         std::span<const WARPDraw> draws) {
  struct Settings : rex::gpu::XenosSettings {
    Settings() { REQUIRE(REX_SETTINGS().Register(*this)); }
    ~Settings() { REX_SETTINGS().Unregister(*this); }
  };
  Settings settings;
  PreparedDXBC prepared(ucode, rex::xenos::ShaderType::kPixel, false, settings,
                        rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                        [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                          modification.pixel.interpolator_mask = 0;
                          modification.pixel.param_gen_enable = false;
                        });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  const std::vector<std::vector<Float4>> results =
      device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1);
  std::vector<Float4> colors;
  colors.reserve(results.size());
  for (const std::vector<Float4>& pixels : results) {
    colors.push_back(pixels[0]);
  }
  return colors;
}

}  // namespace rex::test
