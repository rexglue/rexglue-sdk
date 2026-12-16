/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the DXBC EDRAM dump emitter out of the render target cache,
 *              added the resolution-scaled direct resolve layout
 */

#include "gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.h"

#include <cstring>

#include <rex/bit.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/render_target/direct_resolve.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "thirdparty/dxbc/DXBCChecksum.h"

namespace rex::gpu {

bool BuildEDRAMDumpShaderDXBC(EDRAMDumpShaderKey key, const EDRAMDumpShaderDXBCOptions& options,
                              std::vector<u32>& shader_out) {
  // shader_out.resize() invalidates pointers and zeroes the new memory.
  shader_out.clear();
  if ((key.direct_resolve && (key.source_scale_native || key.native_layout)) ||
      (key.native_layout && !key.source_scale_native)) {
    return false;
  }

  shader_out.resize(sizeof(dxbc::ContainerHeader) / sizeof(u32) + dxbc::kBlobCount);
  u32 blob_offset_position_dwords = sizeof(dxbc::ContainerHeader) / sizeof(u32);
  u32 blob_position_dwords = static_cast<u32>(shader_out.size());

  u32 name_ptr;

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 rdef_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;

  shader_out.resize(rdef_position_dwords + sizeof(dxbc::RDEFHeader) / sizeof(u32));
  dxbc::AppendAlignedString(shader_out, "ReXGlue");

  // Constant types are uint only, named "dword" when scalar.
  name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
  u32 rdef_dword_name_ptr = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "dword");
  u32 rdef_type_uint_position_dwords = static_cast<u32>(shader_out.size());
  u32 rdef_type_uint_ptr =
      static_cast<u32>((rdef_type_uint_position_dwords - rdef_position_dwords) * sizeof(u32));
  shader_out.resize(rdef_type_uint_position_dwords + sizeof(dxbc::RDEFType) / sizeof(u32));
  {
    auto& rdef_type_uint =
        *reinterpret_cast<dxbc::RDEFType*>(shader_out.data() + rdef_type_uint_position_dwords);
    rdef_type_uint.variable_class = dxbc::RDEFVariableClass::kScalar;
    rdef_type_uint.variable_type = dxbc::RDEFVariableType::kUInt;
    rdef_type_uint.row_count = 1;
    rdef_type_uint.column_count = 1;
    rdef_type_uint.name_ptr = rdef_dword_name_ptr;
  }
  // The direct resolve constants are a uint4 and a uint3.
  u32 rdef_type_uint4_ptr = 0, rdef_type_uint3_ptr = 0;
  if (key.direct_resolve) {
    name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
    u32 rdef_uint4_name_ptr = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "uint4");
    u32 rdef_uint3_name_ptr = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "uint3");
    u32 rdef_types_position_dwords = static_cast<u32>(shader_out.size());
    rdef_type_uint4_ptr =
        static_cast<u32>((rdef_types_position_dwords - rdef_position_dwords) * sizeof(u32));
    rdef_type_uint3_ptr = static_cast<u32>(rdef_type_uint4_ptr + sizeof(dxbc::RDEFType));
    shader_out.resize(rdef_types_position_dwords + sizeof(dxbc::RDEFType) / sizeof(u32) * 2);
    auto rdef_types =
        reinterpret_cast<dxbc::RDEFType*>(shader_out.data() + rdef_types_position_dwords);
    for (u32 i = 0; i < 2; ++i) {
      rdef_types[i].variable_class = dxbc::RDEFVariableClass::kVector;
      rdef_types[i].variable_type = dxbc::RDEFVariableType::kUInt;
      rdef_types[i].row_count = 1;
      rdef_types[i].column_count = i ? 3 : 4;
      rdef_types[i].name_ptr = i ? rdef_uint3_name_ptr : rdef_uint4_name_ptr;
    }
  }

  enum Constant : u8 {
    kConstantOffsets,
    kConstantPitches,
    kConstantCountDump,
    // EDRAM info, coordinate info, destination info and destination coordinate info.
    kConstantResolveInfo = kConstantCountDump,
    // Destination base, height / 8 and the dispatch tile.
    kConstantResolveDest,
    kConstantCountDirect,
  };
  u32 constant_count = key.direct_resolve ? kConstantCountDirect : kConstantCountDump;
  u32 cbuffer_count = kEDRAMDumpShaderDXBCCbufferCount + static_cast<u32>(key.direct_resolve);
  name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
  u32 rdef_xe_edram_dump_offsets_name_ptr = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "xe_edram_dump_offsets");
  u32 rdef_xe_edram_dump_pitches_name_ptr = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "xe_edram_dump_pitches");
  u32 rdef_xe_resolve_info_name_ptr = name_ptr;
  u32 rdef_xe_resolve_dest_name_ptr = name_ptr;
  u32 rdef_xe_edram_dump_resolve_name_ptr = name_ptr;
  if (key.direct_resolve) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_resolve_info");
    rdef_xe_resolve_dest_name_ptr = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_resolve_dest_info");
    rdef_xe_edram_dump_resolve_name_ptr = name_ptr;
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_edram_dump_resolve");
  }
  u32 rdef_constants_position_dwords = static_cast<u32>(shader_out.size());
  u32 rdef_constants_ptr =
      static_cast<u32>((rdef_constants_position_dwords - rdef_position_dwords) * sizeof(u32));
  shader_out.resize(rdef_constants_position_dwords +
                    sizeof(dxbc::RDEFVariable) / sizeof(u32) * constant_count);
  {
    auto rdef_constants =
        reinterpret_cast<dxbc::RDEFVariable*>(shader_out.data() + rdef_constants_position_dwords);
    dxbc::RDEFVariable& rdef_constant_offsets = rdef_constants[kConstantOffsets];
    rdef_constant_offsets.name_ptr = rdef_xe_edram_dump_offsets_name_ptr;
    rdef_constant_offsets.size_bytes = sizeof(u32);
    rdef_constant_offsets.flags = dxbc::kRdefVariableFlagUsed;
    rdef_constant_offsets.type_ptr = rdef_type_uint_ptr;
    rdef_constant_offsets.start_texture = UINT32_MAX;
    rdef_constant_offsets.start_sampler = UINT32_MAX;
    dxbc::RDEFVariable& rdef_constant_pitches = rdef_constants[kConstantPitches];
    rdef_constant_pitches.name_ptr = rdef_xe_edram_dump_pitches_name_ptr;
    rdef_constant_pitches.size_bytes = sizeof(u32);
    rdef_constant_pitches.flags = dxbc::kRdefVariableFlagUsed;
    rdef_constant_pitches.type_ptr = rdef_type_uint_ptr;
    rdef_constant_pitches.start_texture = UINT32_MAX;
    rdef_constant_pitches.start_sampler = UINT32_MAX;
    if (key.direct_resolve) {
      dxbc::RDEFVariable& rdef_constant_resolve_info = rdef_constants[kConstantResolveInfo];
      rdef_constant_resolve_info.name_ptr = rdef_xe_resolve_info_name_ptr;
      rdef_constant_resolve_info.size_bytes = sizeof(u32) * 4;
      rdef_constant_resolve_info.flags = dxbc::kRdefVariableFlagUsed;
      rdef_constant_resolve_info.type_ptr = rdef_type_uint4_ptr;
      rdef_constant_resolve_info.start_texture = UINT32_MAX;
      rdef_constant_resolve_info.start_sampler = UINT32_MAX;
      dxbc::RDEFVariable& rdef_constant_resolve_dest = rdef_constants[kConstantResolveDest];
      rdef_constant_resolve_dest.name_ptr = rdef_xe_resolve_dest_name_ptr;
      rdef_constant_resolve_dest.start_offset_bytes = sizeof(u32) * 4;
      rdef_constant_resolve_dest.size_bytes = sizeof(u32) * 3;
      rdef_constant_resolve_dest.flags = dxbc::kRdefVariableFlagUsed;
      rdef_constant_resolve_dest.type_ptr = rdef_type_uint3_ptr;
      rdef_constant_resolve_dest.start_texture = UINT32_MAX;
      rdef_constant_resolve_dest.start_sampler = UINT32_MAX;
    }
  }

  // Constant buffers reuse the constant names.
  u32 rdef_cbuffer_position_dwords = static_cast<u32>(shader_out.size());
  shader_out.resize(rdef_cbuffer_position_dwords +
                    sizeof(dxbc::RDEFCbuffer) / sizeof(u32) * cbuffer_count);
  {
    auto rdef_cbuffers =
        reinterpret_cast<dxbc::RDEFCbuffer*>(shader_out.data() + rdef_cbuffer_position_dwords);
    dxbc::RDEFCbuffer& rdef_cbuffer_offsets = rdef_cbuffers[kEDRAMDumpShaderDXBCCbufferOffsets];
    rdef_cbuffer_offsets.name_ptr = rdef_xe_edram_dump_offsets_name_ptr;
    rdef_cbuffer_offsets.variable_count = 1;
    rdef_cbuffer_offsets.variables_ptr =
        static_cast<u32>(rdef_constants_ptr + sizeof(dxbc::RDEFVariable) * kConstantOffsets);
    rdef_cbuffer_offsets.size_vector_aligned_bytes = sizeof(u32) * 4;
    dxbc::RDEFCbuffer& rdef_cbuffer_pitches = rdef_cbuffers[kEDRAMDumpShaderDXBCCbufferPitches];
    rdef_cbuffer_pitches.name_ptr = rdef_xe_edram_dump_pitches_name_ptr;
    rdef_cbuffer_pitches.variable_count = 1;
    rdef_cbuffer_pitches.variables_ptr =
        static_cast<u32>(rdef_constants_ptr + sizeof(dxbc::RDEFVariable) * kConstantPitches);
    rdef_cbuffer_pitches.size_vector_aligned_bytes = sizeof(u32) * 4;
    if (key.direct_resolve) {
      dxbc::RDEFCbuffer& rdef_cbuffer_resolve =
          rdef_cbuffers[kEDRAMDumpShaderDXBCCbufferDirectResolve];
      rdef_cbuffer_resolve.name_ptr = rdef_xe_edram_dump_resolve_name_ptr;
      rdef_cbuffer_resolve.variable_count = 2;
      rdef_cbuffer_resolve.variables_ptr =
          static_cast<u32>(rdef_constants_ptr + sizeof(dxbc::RDEFVariable) * kConstantResolveInfo);
      rdef_cbuffer_resolve.size_vector_aligned_bytes = sizeof(u32) * 4 * 2;
    }
  }

  u32 rdef_binding_count = 1 + key.is_depth + 1 + cbuffer_count;
  name_ptr = static_cast<u32>((shader_out.size() - rdef_position_dwords) * sizeof(u32));
  u32 rdef_xe_edram_dump_source_name_ptr = name_ptr;
  name_ptr += dxbc::AppendAlignedString(shader_out, "xe_edram_dump_source");
  u32 rdef_xe_edram_dump_stencil_name_ptr = name_ptr;
  if (key.is_depth) {
    name_ptr += dxbc::AppendAlignedString(shader_out, "xe_edram_dump_stencil");
  }
  u32 rdef_xe_edram_name_ptr = name_ptr;
  name_ptr +=
      dxbc::AppendAlignedString(shader_out, key.direct_resolve ? "xe_resolve_dest" : "xe_edram");
  u32 rdef_binding_position_dwords = static_cast<u32>(shader_out.size());
  shader_out.resize(rdef_binding_position_dwords +
                    sizeof(dxbc::RDEFInputBind) / sizeof(u32) * rdef_binding_count);
  bool source_is_uint = !key.is_depth && options.source_is_uint;
  dxbc::ResourceReturnType source_return_type =
      source_is_uint ? dxbc::ResourceReturnType::kUInt : dxbc::ResourceReturnType::kFloat;
  u32 source_component_count =
      key.is_depth ? 1 : xenos::GetColorRenderTargetFormatComponentCount(key.GetColorFormat());
  bool format_is_64bpp =
      !key.is_depth && xenos::IsColorRenderTargetFormat64bpp(key.GetColorFormat());
  {
    auto rdef_bindings =
        reinterpret_cast<dxbc::RDEFInputBind*>(shader_out.data() + rdef_binding_position_dwords);
    u32 rdef_binding_index = 0;
    dxbc::RDEFInputBind& rdef_binding_source = rdef_bindings[rdef_binding_index++];
    rdef_binding_source.name_ptr = rdef_xe_edram_dump_source_name_ptr;
    rdef_binding_source.type = dxbc::RDEFInputType::kTexture;
    rdef_binding_source.return_type = source_return_type;
    if (key.msaa_samples != xenos::MSAASamples::k1X) {
      rdef_binding_source.dimension = dxbc::RDEFDimension::kSRVTexture2DMS;
      // Sample count is dynamic on Shader Model 5.
    } else {
      rdef_binding_source.dimension = dxbc::RDEFDimension::kSRVTexture2D;
      rdef_binding_source.sample_count = UINT32_MAX;
    }
    rdef_binding_source.bind_count = 1;
    rdef_binding_source.flags = (source_component_count - 1) << dxbc::kRDEFInputFlagComponentsShift;
    if (key.is_depth) {
      dxbc::RDEFInputBind& rdef_binding_stencil = rdef_bindings[rdef_binding_index++];
      rdef_binding_stencil.name_ptr = rdef_xe_edram_dump_stencil_name_ptr;
      rdef_binding_stencil.type = dxbc::RDEFInputType::kTexture;
      rdef_binding_stencil.return_type = dxbc::ResourceReturnType::kUInt;
      rdef_binding_stencil.dimension = rdef_binding_source.dimension;
      rdef_binding_stencil.sample_count = rdef_binding_source.sample_count;
      rdef_binding_stencil.bind_point = 1;
      rdef_binding_stencil.bind_count = 1;
      rdef_binding_stencil.flags = dxbc::kRdefInputFlags2Component;
      rdef_binding_stencil.id = 1;
    }
    dxbc::RDEFInputBind& rdef_binding_edram = rdef_bindings[rdef_binding_index++];
    rdef_binding_edram.name_ptr = rdef_xe_edram_name_ptr;
    rdef_binding_edram.type = dxbc::RDEFInputType::kUAVRWTyped;
    rdef_binding_edram.return_type = dxbc::ResourceReturnType::kUInt;
    rdef_binding_edram.dimension = dxbc::RDEFDimension::kUAVBuffer;
    rdef_binding_edram.sample_count = UINT32_MAX;
    rdef_binding_edram.bind_count = 1;
    // The direct resolve shaders store 16-byte blocks of the guest texture.
    rdef_binding_edram.flags = key.direct_resolve ? dxbc::kRdefInputFlags4Component
                               : format_is_64bpp  ? dxbc::kRdefInputFlags2Component
                                                  : 0;
    dxbc::RDEFInputBind& rdef_binding_offsets = rdef_bindings[rdef_binding_index++];
    rdef_binding_offsets.name_ptr = rdef_xe_edram_dump_offsets_name_ptr;
    rdef_binding_offsets.type = dxbc::RDEFInputType::kCbuffer;
    rdef_binding_offsets.bind_point = kEDRAMDumpShaderDXBCCbufferOffsets;
    rdef_binding_offsets.bind_count = 1;
    rdef_binding_offsets.flags = dxbc::kRDEFInputFlagUserPacked;
    rdef_binding_offsets.id = kEDRAMDumpShaderDXBCCbufferOffsets;
    dxbc::RDEFInputBind& rdef_binding_pitches = rdef_bindings[rdef_binding_index++];
    rdef_binding_pitches.name_ptr = rdef_xe_edram_dump_pitches_name_ptr;
    rdef_binding_pitches.type = dxbc::RDEFInputType::kCbuffer;
    rdef_binding_pitches.bind_point = kEDRAMDumpShaderDXBCCbufferPitches;
    rdef_binding_pitches.bind_count = 1;
    rdef_binding_pitches.flags = dxbc::kRDEFInputFlagUserPacked;
    rdef_binding_pitches.id = kEDRAMDumpShaderDXBCCbufferPitches;
    if (key.direct_resolve) {
      dxbc::RDEFInputBind& rdef_binding_resolve = rdef_bindings[rdef_binding_index++];
      rdef_binding_resolve.name_ptr = rdef_xe_edram_dump_resolve_name_ptr;
      rdef_binding_resolve.type = dxbc::RDEFInputType::kCbuffer;
      rdef_binding_resolve.bind_point = kEDRAMDumpShaderDXBCCbufferDirectResolve;
      rdef_binding_resolve.bind_count = 1;
      rdef_binding_resolve.flags = dxbc::kRDEFInputFlagUserPacked;
      rdef_binding_resolve.id = kEDRAMDumpShaderDXBCCbufferDirectResolve;
    }
  }

  {
    auto& rdef_header =
        *reinterpret_cast<dxbc::RDEFHeader*>(shader_out.data() + rdef_position_dwords);
    rdef_header.cbuffer_count = cbuffer_count;
    rdef_header.cbuffers_ptr =
        static_cast<u32>((rdef_cbuffer_position_dwords - rdef_position_dwords) * sizeof(u32));
    rdef_header.input_bind_count = rdef_binding_count;
    rdef_header.input_binds_ptr =
        static_cast<u32>((rdef_binding_position_dwords - rdef_position_dwords) * sizeof(u32));
    rdef_header.shader_model = dxbc::RDEFShaderModel::kComputeShader51;
    rdef_header.compile_flags =
        dxbc::kCompileFlagNoPreshader | dxbc::kCompileFlagPreferFlowControl |
        dxbc::kCompileFlagIEEEStrictness | dxbc::kCompileFlagAllResourcesBound;
    rdef_header.generator_name_ptr = sizeof(dxbc::RDEFHeader);
    rdef_header.fourcc = dxbc::RDEFHeader::FourCC::k51;
    rdef_header.InitializeSizes();
  }

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kResourceDefinition;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  for (u32 i = 0; i < 2; ++i) {
    shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
    u32 signature_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
    shader_out.resize(signature_position_dwords + sizeof(dxbc::Signature) / sizeof(u32));
    {
      auto& signature =
          *reinterpret_cast<dxbc::Signature*>(shader_out.data() + signature_position_dwords);
      // The signature is empty, so the parameter pointer is at the end.
      signature.parameter_info_ptr = sizeof(dxbc::Signature);
    }
    {
      auto& blob_header =
          *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
      blob_header.fourcc = i ? dxbc::BlobHeader::FourCC::kOutputSignature
                             : dxbc::BlobHeader::FourCC::kInputSignature;
      blob_position_dwords = static_cast<u32>(shader_out.size());
      blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                               shader_out[blob_offset_position_dwords++];
    }
  }

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 shex_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(shex_position_dwords);

  shader_out.push_back(dxbc::VersionToken(dxbc::ProgramType::kComputeShader, 5, 1));
  shader_out.push_back(0);

  dxbc::Statistics stat{};
  dxbc::Assembler a(shader_out, stat);

  a.OpDclGlobalFlags(dxbc::kGlobalFlagAllResourcesBound);
  a.OpDclConstantBuffer(
      dxbc::Src::CB(dxbc::Src::kDcl, kEDRAMDumpShaderDXBCCbufferOffsets,
                    kEDRAMDumpShaderDXBCCbufferOffsets, kEDRAMDumpShaderDXBCCbufferOffsets),
      1);
  a.OpDclConstantBuffer(
      dxbc::Src::CB(dxbc::Src::kDcl, kEDRAMDumpShaderDXBCCbufferPitches,
                    kEDRAMDumpShaderDXBCCbufferPitches, kEDRAMDumpShaderDXBCCbufferPitches),
      1);
  if (key.direct_resolve) {
    a.OpDclConstantBuffer(dxbc::Src::CB(dxbc::Src::kDcl, kEDRAMDumpShaderDXBCCbufferDirectResolve,
                                        kEDRAMDumpShaderDXBCCbufferDirectResolve,
                                        kEDRAMDumpShaderDXBCCbufferDirectResolve),
                          2);
  }
  dxbc::ResourceDimension source_dimension = key.msaa_samples != xenos::MSAASamples::k1X
                                                 ? dxbc::ResourceDimension::kTexture2DMS
                                                 : dxbc::ResourceDimension::kTexture2D;
  a.OpDclResource(
      source_dimension,
      dxbc::ResourceReturnTypeX4Token(source_is_uint ? dxbc::ResourceReturnType::kUInt
                                                     : dxbc::ResourceReturnType::kFloat),
      dxbc::Src::T(dxbc::Src::kDcl, 0, 0, 0));
  if (key.is_depth) {
    a.OpDclResource(source_dimension,
                    dxbc::ResourceReturnTypeX4Token(dxbc::ResourceReturnType::kUInt),
                    dxbc::Src::T(dxbc::Src::kDcl, 1, 1, 1));
  }
  a.OpDclUnorderedAccessViewTyped(dxbc::ResourceDimension::kBuffer, 0,
                                  dxbc::ResourceReturnTypeX4Token(dxbc::ResourceReturnType::kUInt),
                                  dxbc::Src::U(dxbc::Src::kDcl, 0, 0, 0));
  a.OpDclInput(dxbc::Dest::VThreadID(0b0011));
  // r0 = addressing then conversion scratch, r1 = addressing scratch then data. The direct resolve
  // shaders also keep the run in r2 to r5, and the scaled layout's block placement in r6.
  bool dest_scaled = options.resolution_scale_x > 1 || options.resolution_scale_y > 1;
  stat.temp_register_count = key.direct_resolve ? (dest_scaled ? 7 : 6) : 2;
  a.OpDclTemps(stat.temp_register_count);
  if (key.direct_resolve) {
    a.OpDclThreadGroup(kEDRAMDumpShaderResolveThreadsPerGroupX,
                       kEDRAMDumpShaderResolveThreadsPerGroupY, 1);
  } else {
    a.OpDclThreadGroup(40, 16, 1);
  }

  // Loads the pixel at r0.xy (sample r0.w if multisampled) and packs it into r1.x, or r1.xy at
  // 64bpp, with r0.xyw as scratch.
  auto load_and_pack = [&]() {
    // The source coordinates are r0.xy, and r0.w is the LOD for a single sampled source.
    dxbc::Src source_address_src(dxbc::Src::R(0, 0b11000100));
    if (key.msaa_samples >= xenos::MSAASamples::k2X) {
      a.OpLdMS(dxbc::Dest::R(1, (1 << source_component_count) - 1), source_address_src, 0b0011,
               dxbc::Src::T(0, 0), dxbc::Src::R(0, dxbc::Src::kWWWW));
      if (key.is_depth) {
        a.OpLdMS(dxbc::Dest::R(1, 0b0010), source_address_src, 0b0011, dxbc::Src::T(1, 1),
                 dxbc::Src::R(0, dxbc::Src::kWWWW));
      }
    } else {
      // r0.w = LOD 0 for the single sampled load.
      a.OpMov(dxbc::Dest::R(0, 0b1000), dxbc::Src::LF(0.0f));
      a.OpLd(dxbc::Dest::R(1, (1 << source_component_count) - 1), source_address_src, 0b1011,
             dxbc::Src::T(0, 0));
      if (key.is_depth) {
        a.OpLd(dxbc::Dest::R(1, 0b0010), source_address_src, 0b1011, dxbc::Src::T(1, 1));
      }
    }

    // The packed result goes to r1.x for 32bpp or r1.xy for 64bpp, with r0.xyw as scratch.
    if (key.is_depth) {
      switch (key.GetDepthFormat()) {
        case xenos::DepthRenderTargetFormat::kD24S8:
          // Round to nearest even, as adding +0.5 and truncating turns black into red.
          a.OpMul(dxbc::Dest::R(1, 0b0001), dxbc::Src::R(1, dxbc::Src::kXXXX),
                  dxbc::Src::LF(static_cast<f32>(0xFFFFFF)));
          a.OpRoundNE(dxbc::Dest::R(1, 0b0001), dxbc::Src::R(1, dxbc::Src::kXXXX));
          a.OpFToU(dxbc::Dest::R(1, 0b0001), dxbc::Src::R(1, dxbc::Src::kXXXX));
          break;
        case xenos::DepthRenderTargetFormat::kD24FS8:
          // Uses r0.x as a temp. Conversion in pixel shaders is exact, so it truncates.
          DXBCShaderTranslator::PreClampedDepthTo20e4(a, 1, 0, 1, 0, 0, 0,
                                                      options.depth_float24_round, true);
          break;
      }
      a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(24), dxbc::Src::LU(8),
              dxbc::Src::R(1, dxbc::Src::kXXXX), dxbc::Src::R(1, dxbc::Src::kYYYY));
    } else {
      switch (key.GetColorFormat()) {
        case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA:
          // 8_8_8_8_GAMMA is stored as linear in R16G16B16A16_UNORM.
          REX_ASSERT(!source_is_uint);
          for (u32 i = 0; i < 3; ++i) {
            DXBCShaderTranslator::PreSaturatedLinearToPWLGamma(a, 1, i, 1, i, 0, 0, 0, 1);
          }
          a.OpMAd(dxbc::Dest::R(1), dxbc::Src::R(1), dxbc::Src::LF(255.0f), dxbc::Src::LF(0.5f));
          a.OpFToU(dxbc::Dest::R(1), dxbc::Src::R(1));
          for (u32 i = 1; i < 4; ++i) {
            a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(8), dxbc::Src::LU(i * 8),
                    dxbc::Src::R(1).Select(i), dxbc::Src::R(1, dxbc::Src::kXXXX));
          }
          break;
        case xenos::ColorRenderTargetFormat::k_8_8_8_8:
          if (!source_is_uint) {
            a.OpMAd(dxbc::Dest::R(1), dxbc::Src::R(1), dxbc::Src::LF(255.0f), dxbc::Src::LF(0.5f));
            a.OpFToU(dxbc::Dest::R(1), dxbc::Src::R(1));
          }
          for (u32 i = 1; i < 4; ++i) {
            a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(8), dxbc::Src::LU(i * 8),
                    dxbc::Src::R(1).Select(i), dxbc::Src::R(1, dxbc::Src::kXXXX));
          }
          break;
        case xenos::ColorRenderTargetFormat::k_2_10_10_10:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10:
          if (!source_is_uint) {
            a.OpMAd(dxbc::Dest::R(1), dxbc::Src::R(1),
                    dxbc::Src::LF(1023.0f, 1023.0f, 1023.0f, 3.0f), dxbc::Src::LF(0.5f));
            a.OpFToU(dxbc::Dest::R(1), dxbc::Src::R(1));
          }
          for (u32 i = 1; i < 4; ++i) {
            a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(i == 3 ? 2 : 10), dxbc::Src::LU(i * 10),
                    dxbc::Src::R(1).Select(i), dxbc::Src::R(1, dxbc::Src::kXXXX));
          }
          break;
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
        case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16:
          // Float16 has a wider range for color and alpha, and NaNs, so color is clamped.
          DXBCShaderTranslator::UnclampedFloat32To7e3(a, 1, 0, 1, 0, 0, 0);
          for (u32 i = 1; i < 3; ++i) {
            DXBCShaderTranslator::UnclampedFloat32To7e3(a, 0, 0, 1, i, 0, 1);
            a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(10), dxbc::Src::LU(i * 10),
                    dxbc::Src::R(0, dxbc::Src::kXXXX), dxbc::Src::R(1, dxbc::Src::kXXXX));
          }
          a.OpMov(dxbc::Dest::R(1, 0b1000), dxbc::Src::R(1, dxbc::Src::kWWWW), true);
          a.OpMAd(dxbc::Dest::R(1, 0b1000), dxbc::Src::R(1, dxbc::Src::kWWWW), dxbc::Src::LF(3.0f),
                  dxbc::Src::LF(0.5f));
          a.OpFToU(dxbc::Dest::R(1, 0b1000), dxbc::Src::R(1, dxbc::Src::kWWWW));
          a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(2), dxbc::Src::LU(30),
                  dxbc::Src::R(1, dxbc::Src::kWWWW), dxbc::Src::R(1, dxbc::Src::kXXXX));
          break;
        case xenos::ColorRenderTargetFormat::k_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
          REX_ASSERT(source_is_uint);
          a.OpBFI(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(16), dxbc::Src::LU(16),
                  dxbc::Src::R(1, dxbc::Src::kYYYY), dxbc::Src::R(1, dxbc::Src::kXXXX));
          break;
        case xenos::ColorRenderTargetFormat::k_16_16_16_16:
        case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
          REX_ASSERT(source_is_uint);
          a.OpBFI(dxbc::Dest::R(1, 0b0011), dxbc::Src::LU(16), dxbc::Src::LU(16),
                  dxbc::Src::R(1, 0b1101), dxbc::Src::R(1, 0b1000));
          break;
        case xenos::ColorRenderTargetFormat::k_32_FLOAT:
        case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
          REX_ASSERT(source_is_uint);
          break;
      }
    }
  };

  u32 draw_resolution_scale_x = key.native_layout ? 1 : options.resolution_scale_x;
  u32 draw_resolution_scale_y = key.native_layout ? 1 : options.resolution_scale_y;

  if (!key.direct_resolve) {
    u32 tile_width = (xenos::kEDRAMTileWidthSamples * draw_resolution_scale_x) >>
                     static_cast<u32>(format_is_64bpp);
    u32 tile_height = xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y;

    // r0.xy = sample XY within the tile, r0.zw = tile XY.
    a.OpUDiv(dxbc::Dest::R(0, 0b1100), dxbc::Dest::R(0, 0b0011), dxbc::Src::VThreadID(0b01000100),
             dxbc::Src::LU(tile_width, tile_height, tile_width, tile_height));

    a.OpUBFE(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(xenos::kEDRAMPitchTilesBits), dxbc::Src::LU(0),
             dxbc::Src::CB(kEDRAMDumpShaderDXBCCbufferPitches, kEDRAMDumpShaderDXBCCbufferPitches,
                           0, dxbc::Src::kXXXX));
    a.OpUMAd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kWWWW),
             dxbc::Src::R(1, dxbc::Src::kXXXX), dxbc::Src::R(0, dxbc::Src::kZZZZ));

    // r0.z = first EDRAM tile index of the dispatch, r0.w = tile index relative to the dump base.
    a.OpUBFE(dxbc::Dest::R(0, 0b0100), dxbc::Src::LU(xenos::kEDRAMBaseTilesBits + 1),
             dxbc::Src::LU(0),
             dxbc::Src::CB(kEDRAMDumpShaderDXBCCbufferOffsets, kEDRAMDumpShaderDXBCCbufferOffsets,
                           0, dxbc::Src::kXXXX));
    // r0.w is unwrapped, so after subtracting the base the texture address stays nonnegative.
    a.OpIAdd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kWWWW),
             dxbc::Src::R(0, dxbc::Src::kZZZZ));
    // r0.z = wrapped tile index in the EDRAM.
    a.OpAnd(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, dxbc::Src::kWWWW),
            dxbc::Src::LU(xenos::kEDRAMTileCount - 1));
    a.OpUMAd(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, dxbc::Src::kZZZZ),
             dxbc::Src::LU(draw_resolution_scale_x * draw_resolution_scale_y *
                           (xenos::kEDRAMTileWidthSamples >> static_cast<u32>(format_is_64bpp)) *
                           xenos::kEDRAMTileHeightSamples),
             dxbc::Src::R(0, dxbc::Src::kXXXX));
    // r0.z = sample offset in the EDRAM without the depth column swapping.
    a.OpUMAd(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, dxbc::Src::kYYYY), dxbc::Src::LU(tile_width),
             dxbc::Src::R(0, dxbc::Src::kZZZZ));
    if (key.is_depth) {
      u32 tile_width_half = tile_width >> 1;
      // r1.x = all ones in the right 40-sample half, 0 otherwise.
      a.OpUGE(dxbc::Dest::R(1, 0b0001), dxbc::Src::R(0, dxbc::Src::kXXXX),
              dxbc::Src::LU(tile_width_half));
      // r1.x = offset swapping the 40-sample halves for depth.
      a.OpMovC(dxbc::Dest::R(1, 0b0001), dxbc::Src::R(1, dxbc::Src::kXXXX),
               dxbc::Src::LI(-static_cast<i32>(tile_width_half)),
               dxbc::Src::LI(static_cast<i32>(tile_width_half)));
      // r0.z = final EDRAM sample offset with the 40-sample columns swapped.
      a.OpIAdd(dxbc::Dest::R(0, 0b0100), dxbc::Src::R(0, dxbc::Src::kZZZZ),
               dxbc::Src::R(1, dxbc::Src::kXXXX));
    }

    // r1.x = source texture base tile index.
    a.OpUBFE(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(xenos::kEDRAMBaseTilesBits),
             dxbc::Src::LU(xenos::kEDRAMBaseTilesBits + 1),
             dxbc::Src::CB(kEDRAMDumpShaderDXBCCbufferOffsets, kEDRAMDumpShaderDXBCCbufferOffsets,
                           0, dxbc::Src::kXXXX));
    // r0.w = linear tile index in the source texture.
    a.OpIAdd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kWWWW),
             -dxbc::Src::R(1, dxbc::Src::kXXXX));
    // The tiles of a source in the next period are a period of rows further.
    a.OpUBFE(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(1),
             dxbc::Src::LU(xenos::kEDRAMBaseTilesBits * 2 + 1),
             dxbc::Src::CB(kEDRAMDumpShaderDXBCCbufferOffsets, kEDRAMDumpShaderDXBCCbufferOffsets,
                           0, dxbc::Src::kXXXX));
    a.OpUMAd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(1, dxbc::Src::kXXXX),
             dxbc::Src::LU(xenos::kEDRAMTileCount), dxbc::Src::R(0, dxbc::Src::kWWWW));
    // r1.x = source texture pitch in tiles.
    a.OpUBFE(dxbc::Dest::R(1, 0b0001), dxbc::Src::LU(xenos::kEDRAMPitchTilesBits),
             dxbc::Src::LU(xenos::kEDRAMPitchTilesBits),
             dxbc::Src::CB(kEDRAMDumpShaderDXBCCbufferPitches, kEDRAMDumpShaderDXBCCbufferPitches,
                           0, dxbc::Src::kXXXX));
    // r0.w = tile X in the source texture, r1.x = tile row.
    a.OpUDiv(dxbc::Dest::R(1, 0b0001), dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kWWWW),
             dxbc::Src::R(1, dxbc::Src::kXXXX));
    // r0.xy = sample XY within the source texture.
    a.OpUMAd(dxbc::Dest::R(0, 0b0001), dxbc::Src::R(0, dxbc::Src::kWWWW), dxbc::Src::LU(tile_width),
             dxbc::Src::R(0, dxbc::Src::kXXXX));
    a.OpUMAd(dxbc::Dest::R(0, 0b0010), dxbc::Src::R(1, dxbc::Src::kXXXX),
             dxbc::Src::LU(xenos::kEDRAMTileHeightSamples * draw_resolution_scale_y),
             dxbc::Src::R(0, dxbc::Src::kYYYY));
    if (key.msaa_samples >= xenos::MSAASamples::k2X) {
      if (key.msaa_samples >= xenos::MSAASamples::k4X) {
        // 4x sample index in r0.w, bit 0 horizontal and bit 1 vertical.
        a.OpAnd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kXXXX), dxbc::Src::LU(1));
        a.OpBFI(dxbc::Dest::R(0, 0b1000), dxbc::Src::LU(1), dxbc::Src::LU(1),
                dxbc::Src::R(0, dxbc::Src::kYYYY), dxbc::Src::R(0, dxbc::Src::kWWWW));
        // r0.xy = pixel XY in the source texture.
        a.OpUShR(dxbc::Dest::R(0, 0b0011), dxbc::Src::R(0), dxbc::Src::LU(1));
      } else {
        // 2x sample index in r0.w is the vertical sample, converted from the guest to
        // Direct3D 10.1+.
        a.OpAnd(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kYYYY), dxbc::Src::LU(1));
        a.OpMovC(dxbc::Dest::R(0, 0b1000), dxbc::Src::R(0, dxbc::Src::kWWWW),
                 dxbc::Src::LU(
                     draw_state::GetD3D10SampleIndexForGuest2xMSAA(1, options.msaa_2x_supported)),
                 dxbc::Src::LU(
                     draw_state::GetD3D10SampleIndexForGuest2xMSAA(0, options.msaa_2x_supported)));
        a.OpUShR(dxbc::Dest::R(0, 0b0010), dxbc::Src::R(0, dxbc::Src::kYYYY), dxbc::Src::LU(1));
      }
    }
    // A native source fills every host pixel of its guest pixel in the scaled layout.
    if (key.source_scale_native && (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1)) {
      a.OpUDiv(dxbc::Dest::R(0, 0b0011), dxbc::Dest::Null(), dxbc::Src::R(0),
               dxbc::Src::LU(draw_resolution_scale_x, draw_resolution_scale_y, 1, 1));
    }
    load_and_pack();

    a.OpStoreUAVTyped(dxbc::Dest::U(0, 0), dxbc::Src::R(0, dxbc::Src::kZZZZ), 1,
                      dxbc::Src::R(1, format_is_64bpp ? 0b0100 : dxbc::Src::kXXXX));
  } else {
    // One thread writes a run of destination pixels that the guest layout stores contiguously,
    // mirroring the SPIR-V shaders and GetDirectResolveThread in direct_resolve.h. r0 to r2 are
    // scratch, r2.w the half pixel offset fill of the run, r3.xyz is the source pixel and sample,
    // r3.w the destination address, and r4 and r5 hold the two 16-byte blocks of the run. With
    // resolution scaling, pixels are host pixels and the destination is the scaled layout.
    using dxbc::Dest;
    using dxbc::Src;
    u32 pixels_per_thread = GetEDRAMDumpShaderResolvePixelsPerThread(format_is_64bpp);
    u32 pixels_per_store = pixels_per_thread >> 1;
    u32 msaa_x_log2 = static_cast<u32>(key.msaa_samples >= xenos::MSAASamples::k4X);
    u32 msaa_y_log2 = static_cast<u32>(key.msaa_samples >= xenos::MSAASamples::k2X);
    u32 scale_x = draw_resolution_scale_x;
    u32 scale_y = draw_resolution_scale_y;
    auto [tile_pixels_x, tile_pixels_y] =
        GetDirectResolveTilePixels(format_is_64bpp, key.msaa_samples, scale_x, scale_y);
    u32 fill_extent_x = GetDirectResolveFillExtent(scale_x, true);
    u32 fill_extent_y = GetDirectResolveFillExtent(scale_y, true);
    // Multiplies the guest pixel counts in r0.xy by 8 and the scale.
    auto pixels_from_div_8 = [&]() {
      if (dest_scaled) {
        a.OpUMAd(Dest::R(0, 0b0011), Src::R(0),
                 Src::LU(scale_x << xenos::kResolveAlignmentPixelsLog2,
                         scale_y << xenos::kResolveAlignmentPixelsLog2, 0, 0),
                 Src::LU(0));
      } else {
        a.OpIShL(Dest::R(0, 0b0011), Src::R(0), Src::LU(xenos::kResolveAlignmentPixelsLog2));
      }
    };
    u32 tile_width_samples = tile_pixels_x << msaa_x_log2;
    u32 tile_height_samples = tile_pixels_y << msaa_y_log2;
    u32 bytes_per_block_log2 = 2 + static_cast<u32>(format_is_64bpp);
    auto resolve_constant = [](EDRAMDumpShaderPushConstant constant) {
      u32 index = constant - kEDRAMDumpShaderPushConstantResolveEDRAMInfo;
      return Src::CB(kEDRAMDumpShaderDXBCCbufferDirectResolve,
                     kEDRAMDumpShaderDXBCCbufferDirectResolve, index >> 2)
          .Select(index & 3);
    };
    Src edram_info = resolve_constant(kEDRAMDumpShaderPushConstantResolveEDRAMInfo);
    Src coordinate_info = resolve_constant(kEDRAMDumpShaderPushConstantResolveCoordinateInfo);
    Src dest_info = resolve_constant(kEDRAMDumpShaderPushConstantResolveDestInfo);
    Src dest_coordinate_info =
        resolve_constant(kEDRAMDumpShaderPushConstantResolveDestCoordinateInfo);
    Src dispatch_tile = resolve_constant(kEDRAMDumpShaderPushConstantResolveDispatchTile);
    constexpr u32 kSwizzleZWZW = 0b11101110;
    constexpr u32 kSwizzleXYXY = 0b01000100;
    constexpr u32 kSwizzleYXWZ = 0b10110001;

    // r0.xy = first pixel of the run in the dispatch.
    a.OpIShL(Dest::R(0, 0b0001), Src::VThreadID(Src::kXXXX),
             Src::LU(rex::log2_floor(pixels_per_thread)));
    a.OpMov(Dest::R(0, 0b0010), Src::VThreadID(Src::kYYYY));
    // r2.xy = tile in the dispatch, r2.zw = pixel in the tile. A run never crosses a tile edge.
    a.OpUDiv(Dest::R(2, 0b0011), Dest::R(2, 0b1100), Src::R(0, kSwizzleXYXY),
             Src::LU(tile_pixels_x, tile_pixels_y, tile_pixels_x, tile_pixels_y));
    // r0.z = whether the run is in the dispatch, as the groups round it up.
    a.OpUBFE(Dest::R(0, 0b0100), Src::LU(xenos::kEDRAMPitchTilesBits),
             Src::LU(2 * xenos::kEDRAMPitchTilesBits), dispatch_tile);
    a.OpULT(Dest::R(0, 0b0100), Src::R(2, Src::kXXXX), Src::R(0, Src::kZZZZ));
    // r2.xy = tile in the resolve's tile grid.
    a.OpUBFE(Dest::R(0, 0b0011), Src::LU(xenos::kEDRAMPitchTilesBits),
             Src::LU(0, xenos::kEDRAMPitchTilesBits, 0, 0), dispatch_tile);
    a.OpIAdd(Dest::R(2, 0b0011), Src::R(2), Src::R(0));
    // r1.xy = pixel relative to the resolve rectangle. Pixels of the first tile before the
    // rectangle wrap around and fail the size comparison.
    a.OpUMAd(Dest::R(1, 0b0011), Src::R(2), Src::LU(tile_pixels_x, tile_pixels_y, 0, 0),
             Src::R(2, kSwizzleZWZW));
    a.OpUBFE(Dest::R(0, 0b0011), Src::LU(kDirectResolveCoordinateInfoOffsetXBits, 1, 0, 0),
             Src::LU(kDirectResolveCoordinateInfoOffsetXShift,
                     kDirectResolveCoordinateInfoOffsetYShift, 0, 0),
             coordinate_info);
    pixels_from_div_8();
    a.OpIAdd(Dest::R(1, 0b0011), Src::R(1), -Src::R(0));
    a.OpUBFE(Dest::R(0, 0b0001), Src::LU(kDirectResolveCoordinateInfoWidthBits),
             Src::LU(kDirectResolveCoordinateInfoWidthShift), coordinate_info);
    a.OpMov(Dest::R(0, 0b0010), resolve_constant(kEDRAMDumpShaderPushConstantResolveHeightDiv8));
    pixels_from_div_8();
    a.OpULT(Dest::R(0, 0b0011), Src::R(1), Src::R(0));
    a.OpAnd(Dest::R(0, 0b0100), Src::R(0, Src::kZZZZ), Src::R(0, Src::kXXXX));
    a.OpAnd(Dest::R(0, 0b0100), Src::R(0, Src::kZZZZ), Src::R(0, Src::kYYYY));
    a.OpRetC(false, Src::R(0, Src::kZZZZ));

    // r0.yz = the selected sample, as in XeEdramOffsetBytes: bit 1 of the sample index on X, bit 0
    // on Y. The fast copies select a single sample, so the field is the sample index.
    a.OpUBFE(Dest::R(0, 0b0110), Src::LU(1),
             Src::LU(0, kDirectResolveDestCoordinateInfoSampleSelectShift + 1,
                     kDirectResolveDestCoordinateInfoSampleSelectShift, 0),
             dest_coordinate_info);
    // r2.zw = sample in the tile.
    if (msaa_y_log2) {
      a.OpIShL(Dest::R(2, 0b1100), Src::R(2), Src::LU(0, 0, msaa_x_log2, msaa_y_log2));
    }
    a.OpIAdd(Dest::R(2, 0b1100), Src::R(2), Src::R(0, 0b10010000));
    // r0.x = EDRAM tile of the run.
    a.OpUBFE(Dest::R(0, 0b0011),
             Src::LU(xenos::kEDRAMPitchTilesBits, xenos::kEDRAMBaseTilesBits, 0, 0),
             Src::LU(0, kDirectResolveEDRAMInfoBaseTilesShift, 0, 0), edram_info);
    a.OpIAdd(Dest::R(0, 0b0010), Src::R(0, Src::kYYYY), Src::R(2, Src::kXXXX));
    a.OpUMAd(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::R(2, Src::kYYYY),
             Src::R(0, Src::kYYYY));
    // r0.x = the same tile in the source render target, with its own base and pitch.
    a.OpUBFE(Dest::R(0, 0b0010), Src::LU(xenos::kEDRAMBaseTilesBits),
             Src::LU(xenos::kEDRAMBaseTilesBits + 1),
             Src::CB(kEDRAMDumpShaderDXBCCbufferOffsets, kEDRAMDumpShaderDXBCCbufferOffsets, 0,
                     Src::kXXXX));
    a.OpIAdd(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), -Src::R(0, Src::kYYYY));
    a.OpUBFE(Dest::R(0, 0b0010), Src::LU(xenos::kEDRAMPitchTilesBits),
             Src::LU(xenos::kEDRAMPitchTilesBits),
             Src::CB(kEDRAMDumpShaderDXBCCbufferPitches, kEDRAMDumpShaderDXBCCbufferPitches, 0,
                     Src::kXXXX));
    // r0.x = source tile X, r0.y = source tile row.
    a.OpUDiv(Dest::R(0, 0b0010), Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::R(0, Src::kYYYY));
    // r3.xy = sample in the source render target.
    a.OpUMAd(Dest::R(3, 0b0011), Src::R(0), Src::LU(tile_width_samples, tile_height_samples, 0, 0),
             Src::R(2, kSwizzleZWZW));
    if (key.msaa_samples >= xenos::MSAASamples::k2X) {
      if (key.msaa_samples >= xenos::MSAASamples::k4X) {
        // 4x sample index in r3.z, bit 0 horizontal and bit 1 vertical.
        a.OpAnd(Dest::R(3, 0b0100), Src::R(3, Src::kXXXX), Src::LU(1));
        a.OpBFI(Dest::R(3, 0b0100), Src::LU(1), Src::LU(1), Src::R(3, Src::kYYYY),
                Src::R(3, Src::kZZZZ));
      } else {
        // 2x sample index in r3.z, converted from the guest to Direct3D 10.1+.
        a.OpAnd(Dest::R(3, 0b0100), Src::R(3, Src::kYYYY), Src::LU(1));
        a.OpMovC(
            Dest::R(3, 0b0100), Src::R(3, Src::kZZZZ),
            Src::LU(draw_state::GetD3D10SampleIndexForGuest2xMSAA(1, options.msaa_2x_supported)),
            Src::LU(draw_state::GetD3D10SampleIndexForGuest2xMSAA(0, options.msaa_2x_supported)));
      }
      // r3.xy = pixel in the source render target. The sample stays the same across the run.
      a.OpUShR(Dest::R(3, 0b0011), Src::R(3), Src::LU(msaa_x_log2, msaa_y_log2, 0, 0));
    }
    if (fill_extent_x || fill_extent_y) {
      // The half pixel offset fill of the scaled copies: host pixels in the band left and above
      // the resolve area read the first one past it. r0.yz = umax(fill, dest) - dest, the distance
      // to it. Only the first run of a row is in the band, and its pixel i reads max(r2.w, i).
      constexpr u32 kSwizzleXXYX = 0b00010000;
      a.OpAnd(Dest::R(0, 0b0001), edram_info,
              Src::LU(u32(1) << kDirectResolveEDRAMInfoFillHalfPixelOffsetShift));
      a.OpMovC(Dest::R(0, 0b0110), Src::R(0, Src::kXXXX),
               Src::LU(0, fill_extent_x, fill_extent_y, 0), Src::LU(0));
      a.OpUMax(Dest::R(0, 0b0110), Src::R(0), Src::R(1, kSwizzleXXYX));
      a.OpIAdd(Dest::R(0, 0b0110), Src::R(0), -Src::R(1, kSwizzleXXYX));
      if (fill_extent_y) {
        a.OpIAdd(Dest::R(3, 0b0010), Src::R(3, Src::kYYYY), Src::R(0, Src::kZZZZ));
      }
      if (fill_extent_x) {
        a.OpMov(Dest::R(2, 0b1000), Src::R(0, Src::kYYYY));
      }
    }

    // r1.xy = pixel in the destination texture, XeResolveDestPixelAddress for the run.
    a.OpUBFE(Dest::R(0, 0b0011), Src::LU(kDirectResolveDestCoordinateInfoOffsetBits),
             Src::LU(kDirectResolveDestCoordinateInfoOffsetXShift,
                     kDirectResolveDestCoordinateInfoOffsetYShift, 0, 0),
             dest_coordinate_info);
    pixels_from_div_8();
    a.OpIAdd(Dest::R(1, 0b0011), Src::R(1), Src::R(0));
    if (dest_scaled) {
      // GetDirectResolveScaledDestOffset: r1.xy = the guest 16-byte block and row holding the
      // host block, which the tiled addressing below takes, and r6.xy = the host block within it.
      u32 pixels_per_block_log2 = 4 - bytes_per_block_log2;
      a.OpUShR(Dest::R(1, 0b0001), Src::R(1, Src::kXXXX), Src::LU(pixels_per_block_log2));
      a.OpUDiv(Dest::R(1, 0b0011), Dest::R(6, 0b0011), Src::R(1), Src::LU(scale_x, scale_y, 1, 1));
      // r6.z = distance to the second block of the run, further when it leaves the guest block.
      u32 distance_leaving =
          GetDirectResolveScaledSecondBlockDistance(scale_x - 1, scale_x, scale_y);
      if (scale_x > 1) {
        a.OpIEq(Dest::R(6, 0b0100), Src::R(6, Src::kXXXX), Src::LU(scale_x - 1));
        a.OpMovC(Dest::R(6, 0b0100), Src::R(6, Src::kZZZZ), Src::LU(distance_leaving),
                 Src::LU(GetDirectResolveScaledSecondBlockDistance(0, scale_x, scale_y)));
      } else {
        a.OpMov(Dest::R(6, 0b0100), Src::LU(distance_leaving));
      }
      // r6.x = byte offset of the host block from the guest block's scaled address.
      a.OpUMAd(Dest::R(6, 0b0001), Src::R(6, Src::kXXXX), Src::LU(scale_y), Src::R(6, Src::kYYYY));
      a.OpIShL(Dest::R(6, 0b0001), Src::R(6, Src::kXXXX), Src::LU(4));
      a.OpIShL(Dest::R(1, 0b0001), Src::R(1, Src::kXXXX), Src::LU(pixels_per_block_log2));
    }
    // r2.x = destination pitch in macro tiles.
    a.OpUBFE(Dest::R(2, 0b0001), Src::LU(kDirectResolveDestCoordinateInfoPitchBits), Src::LU(0),
             dest_coordinate_info);
    // r0.x = block offset, r0.y = bank, r0.z = pipe.
    a.OpAnd(Dest::R(1, 0b0100), dest_info, Src::LU(u32(1) << kDirectResolveDestInfoIsArrayShift));
    a.OpIf(true, Src::R(1, Src::kZZZZ));
    {
      // XenosTextureTiledAddress3D. r2.y = slice, r2.z = slice pitch in 16-row macro tiles.
      a.OpUBFE(Dest::R(2, 0b0010), Src::LU(kDirectResolveDestInfoSliceBits),
               Src::LU(kDirectResolveDestInfoSliceShift), dest_info);
      a.OpUBFE(Dest::R(2, 0b0100), Src::LU(kDirectResolveDestCoordinateInfoPitchBits),
               Src::LU(kDirectResolveDestCoordinateInfoHeightShift), dest_coordinate_info);
      a.OpIShL(Dest::R(2, 0b0100), Src::R(2, Src::kZZZZ),
               Src::LU(xenos::kTextureTileWidthHeightLog2 - kDirectResolveMacroTileHeight3DLog2));
      a.OpUShR(Dest::R(0, 0b0001), Src::R(2, Src::kYYYY), Src::LU(2));
      a.OpUShR(Dest::R(0, 0b0010), Src::R(1, Src::kYYYY),
               Src::LU(kDirectResolveMacroTileHeight3DLog2));
      a.OpUMAd(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::R(2, Src::kZZZZ),
               Src::R(0, Src::kYYYY));
      a.OpUShR(Dest::R(0, 0b0010), Src::R(1, Src::kXXXX), Src::LU(5));
      a.OpUMAd(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::R(2, Src::kXXXX),
               Src::R(0, Src::kYYYY));
      a.OpAnd(Dest::R(0, 0b0010), Src::R(1, Src::kXXXX), Src::LU(7));
      a.OpUBFE(Dest::R(0, 0b0100), Src::LU(2), Src::LU(1), Src::R(1, Src::kYYYY));
      a.OpBFI(Dest::R(0, 0b0010), Src::LU(2), Src::LU(3), Src::R(0, Src::kZZZZ),
              Src::R(0, Src::kYYYY));
      a.OpBFI(Dest::R(0, 0b0010), Src::LU(2), Src::LU(5), Src::R(2, Src::kYYYY),
              Src::R(0, Src::kYYYY));
      a.OpBFI(Dest::R(0, 0b0001), Src::LU(25), Src::LU(7), Src::R(0, Src::kXXXX),
              Src::R(0, Src::kYYYY));
      a.OpUShR(Dest::R(0, 0b0010), Src::R(1, Src::kYYYY), Src::LU(3));
      a.OpUShR(Dest::R(0, 0b0100), Src::R(2, Src::kYYYY), Src::LU(2));
      a.OpXOr(Dest::R(0, 0b0010), Src::R(0, Src::kYYYY), Src::R(0, Src::kZZZZ));
      a.OpAnd(Dest::R(0, 0b0010), Src::R(0, Src::kYYYY), Src::LU(1));
      a.OpIShL(Dest::R(0, 0b1000), Src::R(0, Src::kYYYY), Src::LU(1));
    }
    a.OpElse();
    {
      // XenosTextureTiledAddress2D.
      a.OpUShR(Dest::R(0, 0b0001), Src::R(1, Src::kYYYY), Src::LU(5));
      a.OpUShR(Dest::R(0, 0b0010), Src::R(1, Src::kXXXX), Src::LU(5));
      a.OpUMAd(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::R(2, Src::kXXXX),
               Src::R(0, Src::kYYYY));
      a.OpAnd(Dest::R(0, 0b0010), Src::R(1, Src::kXXXX), Src::LU(7));
      a.OpUBFE(Dest::R(0, 0b0100), Src::LU(3), Src::LU(1), Src::R(1, Src::kYYYY));
      a.OpBFI(Dest::R(0, 0b0010), Src::LU(3), Src::LU(3), Src::R(0, Src::kZZZZ),
              Src::R(0, Src::kYYYY));
      a.OpBFI(Dest::R(0, 0b0001), Src::LU(26), Src::LU(6), Src::R(0, Src::kXXXX),
              Src::R(0, Src::kYYYY));
      a.OpUBFE(Dest::R(0, 0b1010), Src::LU(1), Src::LU(0, 4, 0, 3), Src::R(1, Src::kYYYY));
      a.OpIShL(Dest::R(0, 0b1000), Src::R(0, Src::kWWWW), Src::LU(1));
    }
    a.OpEndIf();
    // r0.z = pipe, with the bank or row bit in r0.w.
    a.OpUBFE(Dest::R(0, 0b0100), Src::LU(2), Src::LU(3), Src::R(1, Src::kXXXX));
    a.OpXOr(Dest::R(0, 0b0100), Src::R(0, Src::kZZZZ), Src::R(0, Src::kWWWW));
    a.OpIShL(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::LU(bytes_per_block_log2));
    // r3.w = XenosTextureTiledAddressCombine plus the destination base.
    a.OpAnd(Dest::R(3, 0b1000), Src::R(0, Src::kXXXX), Src::LU(0xF));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(1), Src::LU(4), Src::R(1, Src::kYYYY),
            Src::R(3, Src::kWWWW));
    a.OpUShR(Dest::R(1, 0b0001), Src::R(0, Src::kXXXX), Src::LU(4));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(1), Src::LU(5), Src::R(1, Src::kXXXX),
            Src::R(3, Src::kWWWW));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(2), Src::LU(6), Src::R(0, Src::kZZZZ),
            Src::R(3, Src::kWWWW));
    a.OpUShR(Dest::R(1, 0b0001), Src::R(0, Src::kXXXX), Src::LU(5));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(3), Src::LU(8), Src::R(1, Src::kXXXX),
            Src::R(3, Src::kWWWW));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(1), Src::LU(11), Src::R(0, Src::kYYYY),
            Src::R(3, Src::kWWWW));
    a.OpUShR(Dest::R(1, 0b0001), Src::R(0, Src::kXXXX), Src::LU(8));
    a.OpBFI(Dest::R(3, 0b1000), Src::LU(20), Src::LU(12), Src::R(1, Src::kXXXX),
            Src::R(3, Src::kWWWW));
    if (dest_scaled) {
      // The scaled binding starts at the destination base.
      a.OpUMAd(Dest::R(3, 0b1000), Src::R(3, Src::kWWWW), Src::LU(scale_x * scale_y),
               Src::R(6, Src::kXXXX));
    } else {
      a.OpIAdd(Dest::R(3, 0b1000), Src::R(3, Src::kWWWW),
               resolve_constant(kEDRAMDumpShaderPushConstantResolveDestBase));
    }

    // r4 and r5 = the run, dense dwords, one per pixel at 32bpp and two at 64bpp.
    u32 dwords_per_pixel = 1 + static_cast<u32>(format_is_64bpp);
    for (u32 i = 0; i < pixels_per_thread; ++i) {
      if (i < fill_extent_x) {
        if (i) {
          a.OpUMax(Dest::R(0, 0b0001), Src::R(2, Src::kWWWW), Src::LU(i));
          a.OpIAdd(Dest::R(0, 0b0001), Src::R(3, Src::kXXXX), Src::R(0, Src::kXXXX));
        } else {
          a.OpIAdd(Dest::R(0, 0b0001), Src::R(3, Src::kXXXX), Src::R(2, Src::kWWWW));
        }
      } else if (i) {
        a.OpIAdd(Dest::R(0, 0b0001), Src::R(3, Src::kXXXX), Src::LU(i));
      } else {
        a.OpMov(Dest::R(0, 0b0001), Src::R(3, Src::kXXXX));
      }
      a.OpMov(Dest::R(0, 0b0010), Src::R(3, Src::kYYYY));
      if (key.msaa_samples >= xenos::MSAASamples::k2X) {
        a.OpMov(Dest::R(0, 0b1000), Src::R(3, Src::kZZZZ));
      }
      load_and_pack();
      u32 dword = i * dwords_per_pixel;
      u32 component = dword & 3;
      a.OpMov(Dest::R(4 + (dword >> 2), ((u32(1) << dwords_per_pixel) - 1) << component),
              Src::R(1, !format_is_64bpp ? Src::kXXXX
                        : component      ? kSwizzleXYXY
                                         : Src::kXYZW));
    }

    // What the fast copy does to the bits after reading them back from EDRAM. The red and blue
    // swap is keyed on the resolve's format, not the render target's, like the round trip.
    // r0.x = resolve format, r0.y = swap requested.
    a.OpUBFE(Dest::R(0, 0b0001), Src::LU(xenos::kRenderTargetFormatBits),
             Src::LU(kDirectResolveEDRAMInfoFormatShift), edram_info);
    a.OpAnd(Dest::R(0, 0b0010), dest_info, Src::LU(u32(1) << kDirectResolveDestInfoSwapShift));
    if (!format_is_64bpp) {
      // r0.z = 8_8_8_8 swap, r0.w = 2_10_10_10 swap.
      a.OpIEq(Dest::R(1), Src::R(0, Src::kXXXX),
              Src::LU(static_cast<u32>(xenos::ColorRenderTargetFormat::k_2_10_10_10),
                      static_cast<u32>(xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT),
                      static_cast<u32>(xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10),
                      static_cast<u32>(
                          xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16)));
      a.OpOr(Dest::R(1, 0b0011), Src::R(1), Src::R(1, kSwizzleZWZW));
      a.OpOr(Dest::R(0, 0b1000), Src::R(1, Src::kXXXX), Src::R(1, Src::kYYYY));
      a.OpIEq(Dest::R(1, 0b0011), Src::R(0, Src::kXXXX),
              Src::LU(static_cast<u32>(xenos::ColorRenderTargetFormat::k_8_8_8_8),
                      static_cast<u32>(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA), 0, 0));
      a.OpOr(Dest::R(0, 0b0100), Src::R(1, Src::kXXXX), Src::R(1, Src::kYYYY));
      a.OpMovC(Dest::R(0, 0b1100), Src::R(0, Src::kYYYY), Src::R(0), Src::LU(0));
      for (u32 reg = 4; reg <= 5; ++reg) {
        // XeResolveSwapRedBlue_8_8_8_8 and XeResolveSwapRedBlue_2_10_10_10.
        for (u32 j = 0; j < 2; ++j) {
          u32 bits = j ? 10 : 8;
          u32 shift = j ? 20 : 16;
          a.OpBFI(Dest::R(1), Src::LU(bits), Src::LU(shift), Src::R(reg), Src::R(reg));
          a.OpUShR(Dest::R(2), Src::R(reg), Src::LU(shift));
          a.OpBFI(Dest::R(1), Src::LU(bits), Src::LU(0), Src::R(2), Src::R(1));
          a.OpMovC(Dest::R(reg), Src::R(0).Select(2 + j), Src::R(1), Src::R(reg));
        }
      }
      // r0.y = endian.
      a.OpUBFE(Dest::R(0, 0b0010), Src::LU(kDirectResolveDestInfoEndianBits), Src::LU(0),
               dest_info);
    } else {
      // r0.z = 16_16_16_16 swap.
      a.OpIEq(Dest::R(1, 0b0011), Src::R(0, Src::kXXXX),
              Src::LU(static_cast<u32>(xenos::ColorRenderTargetFormat::k_16_16_16_16),
                      static_cast<u32>(xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT), 0, 0));
      a.OpOr(Dest::R(0, 0b0100), Src::R(1, Src::kXXXX), Src::R(1, Src::kYYYY));
      a.OpMovC(Dest::R(0, 0b0100), Src::R(0, Src::kYYYY), Src::R(0, Src::kZZZZ), Src::LU(0));
      // r0.y = endian, r0.w = 8in64, which exchanges the dwords and then swaps as 8in32.
      a.OpUBFE(Dest::R(0, 0b0010), Src::LU(kDirectResolveDestInfoEndianBits), Src::LU(0),
               dest_info);
      a.OpIEq(Dest::R(0, 0b1000), Src::R(0, Src::kYYYY),
              Src::LU(static_cast<u32>(xenos::Endian128::k8in64)));
      for (u32 reg = 4; reg <= 5; ++reg) {
        // XeResolveSwap4PixelsRedBlue64bpp exchanges the low halves of the two dwords.
        a.OpBFI(Dest::R(1), Src::LU(16), Src::LU(0), Src::R(reg, kSwizzleYXWZ), Src::R(reg));
        a.OpMovC(Dest::R(reg), Src::R(0, Src::kZZZZ), Src::R(1), Src::R(reg));
        a.OpMovC(Dest::R(reg), Src::R(0, Src::kWWWW), Src::R(reg, kSwizzleYXWZ), Src::R(reg));
      }
      a.OpMovC(Dest::R(0, 0b0010), Src::R(0, Src::kWWWW),
               Src::LU(static_cast<u32>(xenos::Endian128::k8in32)), Src::R(0, Src::kYYYY));
    }
    // XeEndianSwap32. r0.z = swap bytes in 16 bits, r0.w = swap halves in 32 bits. 8in128 never
    // needs another thread's dwords in the fast copies and is left alone like there.
    a.OpIEq(Dest::R(1, 0b0111), Src::R(0, Src::kYYYY),
            Src::LU(static_cast<u32>(xenos::Endian128::k8in16),
                    static_cast<u32>(xenos::Endian128::k8in32),
                    static_cast<u32>(xenos::Endian128::k16in32), 0));
    a.OpOr(Dest::R(0, 0b0100), Src::R(1, Src::kXXXX), Src::R(1, Src::kYYYY));
    a.OpOr(Dest::R(0, 0b1000), Src::R(1, Src::kYYYY), Src::R(1, Src::kZZZZ));
    for (u32 reg = 4; reg <= 5; ++reg) {
      a.OpAnd(Dest::R(1), Src::R(reg), Src::LU(0x00FF00FF));
      a.OpIShL(Dest::R(1), Src::R(1), Src::LU(8));
      a.OpUShR(Dest::R(2), Src::R(reg), Src::LU(8));
      a.OpAnd(Dest::R(2), Src::R(2), Src::LU(0x00FF00FF));
      a.OpOr(Dest::R(1), Src::R(1), Src::R(2));
      a.OpMovC(Dest::R(reg), Src::R(0, Src::kZZZZ), Src::R(1), Src::R(reg));
      a.OpUShR(Dest::R(1), Src::R(reg), Src::LU(16));
      a.OpBFI(Dest::R(1), Src::LU(16), Src::LU(16), Src::R(reg), Src::R(1));
      a.OpMovC(Dest::R(reg), Src::R(0, Src::kWWWW), Src::R(1), Src::R(reg));
    }

    // Within a run, the second half is not adjacent to the first in either layout.
    a.OpUShR(Dest::R(0, 0b0001), Src::R(3, Src::kWWWW), Src::LU(4));
    a.OpStoreUAVTyped(Dest::U(0, 0), Src::R(0, Src::kXXXX), 1, Src::R(4));
    a.OpIAdd(Dest::R(0, 0b0001), Src::R(3, Src::kWWWW),
             dest_scaled ? Src::R(6, Src::kZZZZ)
                         : Src::LU(GetDirectResolveTiledAddressXInMacroXor(pixels_per_store,
                                                                           bytes_per_block_log2)));
    a.OpUShR(Dest::R(0, 0b0001), Src::R(0, Src::kXXXX), Src::LU(4));
    a.OpStoreUAVTyped(Dest::U(0, 0), Src::R(0, Src::kXXXX), 1, Src::R(5));
  }

  a.OpRet();

  shader_out[shex_position_dwords + 1] = static_cast<u32>(shader_out.size()) - shex_position_dwords;

  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kShaderEx;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  shader_out[blob_offset_position_dwords] = static_cast<u32>(blob_position_dwords * sizeof(u32));
  u32 stat_position_dwords = blob_position_dwords + dxbc::kBlobHeaderSizeDwords;
  shader_out.resize(stat_position_dwords + sizeof(dxbc::Statistics) / sizeof(u32));
  std::memcpy(shader_out.data() + stat_position_dwords, &stat, sizeof(dxbc::Statistics));
  {
    auto& blob_header =
        *reinterpret_cast<dxbc::BlobHeader*>(shader_out.data() + blob_position_dwords);
    blob_header.fourcc = dxbc::BlobHeader::FourCC::kStatistics;
    blob_position_dwords = static_cast<u32>(shader_out.size());
    blob_header.size_bytes = (blob_position_dwords - dxbc::kBlobHeaderSizeDwords) * sizeof(u32) -
                             shader_out[blob_offset_position_dwords++];
  }

  u32 shader_outsize_bytes = static_cast<u32>(shader_out.size() * sizeof(u32));
  {
    auto& container_header = *reinterpret_cast<dxbc::ContainerHeader*>(shader_out.data());
    container_header.InitializeIdentification();
    container_header.size_bytes = shader_outsize_bytes;
    container_header.blob_count = dxbc::kBlobCount;
    CalculateDXBCChecksum(reinterpret_cast<unsigned char*>(shader_out.data()),
                          static_cast<unsigned int>(shader_outsize_bytes), container_header.hash);
  }
  return true;
}

}  // namespace rex::gpu
