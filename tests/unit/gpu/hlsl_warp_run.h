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
#include <array>
#include <cfloat>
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
#include "gpu/xenos/texture_border_color.h"
#include "gpu/xenos/xenos_settings.h"
#include "hlsl_device_run.h"
#include "shadergen/shader_binding_layout.h"

namespace rex::test {

/**
 * The software device with the root signature of a shader binding layout. A machine without the
 * device, or with a device below shader model 6.0, fails the test.
 */
class HLSLWARPDevice : public WARPDevice {
 public:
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

  /** @return The device, its shader model and its filter precision in one line. */
  std::string GetDescription() const {
    return std::format(
        "software Direct3D 12 device with shader model {}.{}, subtexel precision bits {} and mip "
        "precision bits {}",
        shader_model_ >> 4, shader_model_ & 0xF, GetSubtexelPrecisionBits(), GetMipPrecisionBits());
  }

  /** @return The fraction bits of a texel coordinate, which Direct3D 12 fixes for every device. */
  static constexpr rex::u32 GetSubtexelPrecisionBits() {
    return D3D12_SUBTEXEL_FRACTIONAL_BIT_COUNT;
  }

  /** @return The fraction bits of a LOD, which Direct3D 12 fixes for every device. */
  static constexpr rex::u32 GetMipPrecisionBits() { return D3D12_MIP_LOD_FRACTIONAL_BIT_COUNT; }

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
   *     kHLSLClearValue.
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
    constexpr rex::f32 kClear[] = {kHLSLClearValue, kHLSLClearValue, kHLSLClearValue,
                                   kHLSLClearValue};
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
  /**
   * The integer texture tables of the root signature, and as many float ones. All read one
   * descriptor heap, the float ones from the descriptor after the last integer one.
   */
  static constexpr rex::u32 kTextureTableCount = 4;

  /** The root parameters, in the order CreateLayoutRootSignature adds them. */
  enum RootParameter : rex::u8 {
    kVertexConstants,
    kPixelConstants,
    kSharedConstants,
    kFirstTextureTable,
    kFirstFloatTable = kFirstTextureTable + kTextureTableCount,
    kSamplerTable = kFirstFloatTable + kTextureTableCount,
    kVertexBufferTable,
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
   * the shared block, one table for each integer texture heap of the reference header (spaces 5 to
   * 8), one for each float texture heap (spaces 0, 1, 2 and 4), one for the sampler heap (space
   * 3) and one for the heap of the raw vertex buffer views (space 9).
   */
  void CreateLayoutRootSignature() {
    constexpr UINT kTextureSpaces[2 * kTextureTableCount] = {5, 6, 7, 8, 0, 1, 2, 4};
    D3D12_DESCRIPTOR_RANGE ranges[2 * kTextureTableCount] = {};
    D3D12_ROOT_PARAMETER parameters[kRootParameterCount] = {};
    const std::string_view registers[] = {layout_.vertex_constants.cbuffer_register,
                                          layout_.pixel_constants.cbuffer_register,
                                          layout_.shared_cbuffer_register};
    for (UINT i = 0; i < 3; ++i) {
      parameters[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameters[i].Descriptor = ParseRegister(registers[i]);
    }
    for (UINT i = 0; i < 2 * kTextureTableCount; ++i) {
      ranges[i] = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, kTextureSpaces[i], 0};
      parameters[kFirstTextureTable + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameters[kFirstTextureTable + i].DescriptorTable = {1, &ranges[i]};
    }
    const D3D12_DESCRIPTOR_RANGE sampler_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, UINT_MAX, 0,
                                                  3, 0};
    parameters[kSamplerTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[kSamplerTable].DescriptorTable = {1, &sampler_range};
    const D3D12_DESCRIPTOR_RANGE buffer_range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 9,
                                                 0};
    parameters[kVertexBufferTable].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameters[kVertexBufferTable].DescriptorTable = {1, &buffer_range};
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
    desc.PrimitiveTopologyType = run.topology == HLSLTopology::kPointList
                                     ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
                                     : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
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
      for (u32 j = 0; j < run.vertex_buffers.size(); ++j) {
        WriteVertexElementRow(layout_, run.vertex_buffers[j], {j, run.vertex_buffers[j].offset},
                              block + 2 * size_t{kStageConstantsSize});
      }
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

    u32 integer_count = 1;
    u32 float_count = 1;
    for (const HLSLTexture& texture : run.textures) {
      u32& count = texture.is_float ? float_count : integer_count;
      count = std::max(count, texture.descriptor_index + 1);
    }
    const u32 first_buffer_view = integer_count + float_count;
    const u32 buffer_view_count = std::max<u32>(static_cast<u32>(run.vertex_buffers.size()), 1);
    const u32 view_count = first_buffer_view + buffer_view_count;
    bound.views = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view_count, true);
    const u32 view_increment =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const D3D12_CPU_DESCRIPTOR_HANDLE views_start =
        bound.views->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC null_view = {};
    null_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    null_view.Texture2D.MipLevels = 1;
    for (u32 i = 0; i < first_buffer_view; ++i) {
      null_view.Format = i < integer_count ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
      device_->CreateShaderResourceView(nullptr, &null_view,
                                        {views_start.ptr + SIZE_T{view_increment} * i});
    }
    for (const HLSLTexture& texture : run.textures) {
      const u32 index = texture.descriptor_index + (texture.is_float ? integer_count : 0);
      CreateTextureView(texture, list, {views_start.ptr + SIZE_T{view_increment} * index}, bound);
    }
    for (u32 i = 0; i < buffer_view_count; ++i) {
      const D3D12_CPU_DESCRIPTOR_HANDLE handle = {views_start.ptr +
                                                  SIZE_T{view_increment} * (first_buffer_view + i)};
      CreateVertexBufferView(run, i, handle, bound);
    }
    CreateSamplers(run, bound);

    ID3D12DescriptorHeap* const heaps[] = {bound.views.Get(), bound.samplers.Get()};
    list->SetDescriptorHeaps(2, heaps);
    list->SetGraphicsRootSignature(layout_root_signature_.Get());
    const D3D12_GPU_DESCRIPTOR_HANDLE integer_table =
        bound.views->GetGPUDescriptorHandleForHeapStart();
    const D3D12_GPU_DESCRIPTOR_HANDLE float_table = {integer_table.ptr +
                                                     rex::u64{view_increment} * integer_count};
    for (UINT i = 0; i < kTextureTableCount; ++i) {
      list->SetGraphicsRootDescriptorTable(kFirstTextureTable + i, integer_table);
      list->SetGraphicsRootDescriptorTable(kFirstFloatTable + i, float_table);
    }
    list->SetGraphicsRootDescriptorTable(kSamplerTable,
                                         bound.samplers->GetGPUDescriptorHandleForHeapStart());
    list->SetGraphicsRootDescriptorTable(
        kVertexBufferTable, {integer_table.ptr + rex::u64{view_increment} * first_buffer_view});
    list->IASetPrimitiveTopology(run.topology == HLSLTopology::kPointList
                                     ? D3D_PRIMITIVE_TOPOLOGY_POINTLIST
                                     : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  }

  /** Creates a raw view of a vertex buffer of a run, or a null view past the last one. */
  void CreateVertexBufferView(const HLSLRun& run, rex::u32 index,
                              D3D12_CPU_DESCRIPTOR_HANDLE view_handle, Bound& bound) {
    D3D12_SHADER_RESOURCE_VIEW_DESC view = {};
    view.Format = DXGI_FORMAT_R32_TYPELESS;
    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    if (index >= run.vertex_buffers.size()) {
      view.Buffer.NumElements = 1;
      device_->CreateShaderResourceView(nullptr, &view, view_handle);
      return;
    }
    const std::vector<rex::u32>& words = run.vertex_buffers[index].words;
    REQUIRE(!words.empty());
    const size_t size = sizeof(rex::u32) * words.size();
    ComPtr<ID3D12Resource> buffer =
        CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(buffer->Map(0, nullptr, &mapped)));
    std::memcpy(mapped, words.data(), size);
    buffer->Unmap(0, nullptr);
    view.Buffer.NumElements = static_cast<UINT>(words.size());
    device_->CreateShaderResourceView(buffer.Get(), &view, view_handle);
    bound.uploads.push_back(std::move(buffer));
  }

  /** The sampler desc of the Direct3D 12 texture cache for the parameters of a sampler. */
  static D3D12_SAMPLER_DESC MakeSamplerDesc(const HLSLSampler& sampler) {
    // By ClampMode. The halfway modes and mirror clamp to border are the border mode in the caches.
    static constexpr D3D12_TEXTURE_ADDRESS_MODE kAddressModes[] = {
        D3D12_TEXTURE_ADDRESS_MODE_WRAP,   D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
        D3D12_TEXTURE_ADDRESS_MODE_CLAMP,  D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};
    D3D12_SAMPLER_DESC desc = {.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT,
                               .AddressU = kAddressModes[static_cast<rex::u32>(sampler.clamp_x)],
                               .AddressV = kAddressModes[static_cast<rex::u32>(sampler.clamp_y)],
                               .AddressW = kAddressModes[static_cast<rex::u32>(sampler.clamp_z)],
                               .MipLODBias = 0.0f,
                               .MaxAnisotropy = 1,
                               .ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER,
                               .BorderColor = {},
                               .MinLOD = static_cast<rex::f32>(sampler.mip_min_level),
                               .MaxLOD = FLT_MAX};
    if (sampler.aniso_filter != rex::xenos::AnisoFilter::kDisabled) {
      desc.Filter = D3D12_FILTER_ANISOTROPIC;
      desc.MaxAnisotropy = 1u << (static_cast<rex::u32>(sampler.aniso_filter) - 1);
    } else {
      const auto get_type = [](bool is_linear) {
        return is_linear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
      };
      desc.Filter = D3D12_ENCODE_BASIC_FILTER(
          get_type(sampler.min_linear), get_type(sampler.mag_linear), get_type(sampler.mip_linear),
          D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    }
    const std::array<rex::f32, 4> border_color =
        rex::gpu::GetTextureBorderColor(sampler.border_color, sampler.force_w_to_max);
    std::memcpy(desc.BorderColor, border_color.data(), sizeof(desc.BorderColor));
    if (sampler.is_base_map) {
      desc.MaxLOD = desc.MinLOD;
      if (sampler.aniso_filter == rex::xenos::AnisoFilter::kDisabled) {
        desc.MaxLOD += 0.25f;
      }
    }
    return desc;
  }

  /** Creates the sampler heap of a run. An index without a sampler holds a point sampler. */
  void CreateSamplers(const HLSLRun& run, Bound& bound) {
    using rex::u32;
    u32 count = 1;
    for (const HLSLSampler& sampler : run.samplers) {
      count = std::max(count, sampler.descriptor_index + 1);
    }
    bound.samplers = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, count, true);
    const u32 increment =
        device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    const D3D12_CPU_DESCRIPTOR_HANDLE start = bound.samplers->GetCPUDescriptorHandleForHeapStart();
    const D3D12_SAMPLER_DESC point = MakeSamplerDesc({});
    for (u32 i = 0; i < count; ++i) {
      device_->CreateSampler(&point, {start.ptr + SIZE_T{increment} * i});
    }
    for (const HLSLSampler& sampler : run.samplers) {
      const D3D12_SAMPLER_DESC desc = MakeSamplerDesc(sampler);
      device_->CreateSampler(&desc, {start.ptr + SIZE_T{increment} * sampler.descriptor_index});
    }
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
    const bool is_3d = texture.view_dimension == HLSLViewDimension::k3D;
    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension =
        is_3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = texture.width;
    desc.Height = texture.height;
    desc.DepthOrArraySize = static_cast<UINT16>(texture.depth_or_array_size);
    desc.MipLevels = static_cast<UINT16>(texture.mip_count);
    desc.Format = static_cast<DXGI_FORMAT>(texture.format.dxgi);
    desc.SampleDesc.Count = 1;
    ComPtr<ID3D12Resource> resource =
        CreateResource(desc, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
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
    view.Format = static_cast<DXGI_FORMAT>(
        texture.view_format == HLSLHostFormat{} ? texture.format.dxgi : texture.view_format.dxgi);
    view.Shader4ComponentMapping =
        texture.swizzle | D3D12_SHADER_COMPONENT_MAPPING_ALWAYS_SET_BIT_AVOIDING_ZEROMEM_MISTAKES;
    switch (texture.view_dimension) {
      case HLSLViewDimension::k2D:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        view.Texture2D.MipLevels = texture.GetViewMipCount();
        break;
      case HLSLViewDimension::k2DArray:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.MipLevels = texture.GetViewMipCount();
        view.Texture2DArray.ArraySize = layer_count;
        break;
      case HLSLViewDimension::k3D:
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        view.Texture3D.MipLevels = texture.GetViewMipCount();
        break;
      case HLSLViewDimension::kCube:
        REQUIRE(texture.is_float);
        REQUIRE(layer_count == 6);
        view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        view.TextureCube.MipLevels = texture.GetViewMipCount();
        break;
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
 * @param draws The guest state of each draw, with the float constants by register.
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
  // The emitted HLSL that these results are compared with is fast.
  rex::gpu::DXBCOptions options = ConsoleDXBCOptions();
  options.pixel_math = rex::gpu::MathAccuracy::kFast;
  prepared.Translator().SetOptions(options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  // The translated shader reads a buffer that holds only the constants of its register map.
  const rex::gpu::Shader::ConstantRegisterMap& map = prepared.Shader().GetConstantRegisterMap();
  std::vector<WARPDraw> packed_draws(draws.begin(), draws.end());
  for (size_t i = 0; i < draws.size(); ++i) {
    for (rex::u32 index = 0; index < draws[i].constants.size(); ++index) {
      const rex::u32 packed_index = map.GetPackedFloatConstantIndex(index);
      if (packed_index != UINT32_MAX) {
        packed_draws[i].constants[packed_index] = draws[i].constants[index];
      }
    }
  }
  const std::vector<std::vector<Float4>> results =
      device.Run(prepared.Bytes(), prepared.Shader(), packed_draws, 1, 1);
  std::vector<Float4> colors;
  colors.reserve(results.size());
  for (const std::vector<Float4>& pixels : results) {
    colors.push_back(pixels[0]);
  }
  return colors;
}

}  // namespace rex::test
