/**
 * @file        tests/unit/gpu/hlsl_translator_texture_test.cpp
 * @brief       Texture fetches and compare fetch rules of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/hlsl_translator_test.h"

using namespace hlsl_translator_test;

REX_TEST_CASE(
    "The reference header text of the cube fetch holds the direction rebuild and the signatures",
    "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  const std::string_view direction_signature =
      "float3 getCubeDirection(float3 texCoord, float3 offset, float2 dimensions)";
  CHECK(InOrder(header, {
                            direction_signature,
                            "float2 st = (texCoord.xy + offset.xy / dimensions - 1.0) * 2.0 - 1.0;",
                            "float face = floor(abs(texCoord.z + offset.z));",
                            "face = face < 6.0 ? face : 0.0;",
                            "uint index = (uint)face;",
                            "float side = (index & 1u) != 0u ? -1.0 : 1.0;",
                            "uint axis = index >> 1u;",
                            "if (axis == 0u)",
                            "return float3(side, -st.y, -side * st.x);",
                            "if (axis == 1u)",
                            "return float3(st.x, side, side * st.y);",
                            "return float3(side * st.x, -st.y, side);",
                        }));
  for (const char* signature :
       {"float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
        "rexTextureFetch fetch, float3 texCoord, float3 offset)",
        "float4 tfetchCubeLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
        "rexTextureFetch fetch, float3 texCoord, float3 offset, float lod)",
        "float4 tfetchCubeBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
        "rexTextureFetch fetch, float3 texCoord, float3 offset, float bias)"}) {
    INFO(signature);
    CHECK_STATEMENT(header, signature);
  }
}

REX_TEST_CASE("A cube fetch passes its offset in texels and in faces", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 3;
  fetch.destination = 1;
  fetch.offset_x = 1;
  fetch.offset_y = -1;
  fetch.offset_z = 2;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetchCubeBias(s0_TextureCubeDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xyz, float3(0.5, -0.5, 1.0), 1.0);");
}

REX_TEST_CASE("A 2D texture fetch names its descriptors and applies the offsets",
              "[gpu][shader][hlsl]") {
  Fixture fixture = Pixel();
  fixture.constants = {{"STex", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 3, 1}};
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.source = 0;
  fetch.offset_x = 1;
  fetch.offset_y = -2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  fetch.constant = 3;
  fetch.destination = 2;
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, fixture);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2D(STex_Texture2DDescriptorIndex, STex_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, float2(0.5, -1.0));");
  CHECK_HAS(emitted.text,
            "r2.xyzw = tfetch2D(Mask_Texture2DDescriptorIndex, Mask_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(3), r0.xy, float2(0.5, -1.0));");
  CHECK_HAS(emitted.text,
            "#define STex_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 0)");
  CHECK_HAS(emitted.text,
            "#define STex_SamplerDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 192)");
  CHECK_HAS(emitted.text,
            "#define Mask_Texture2DDescriptorIndex vk::RawBufferLoad<uint>"
            "(g_PushConstants.SharedConstants + 12)");
  CHECK_HAS(emitted.text, "uint Mask_SamplerDescriptorIndex : packoffset(c12.w);");
  CHECK_HAS(emitted.text, "REX_SHARED_CONSTANT_MEMBERS");
}

REX_TEST_CASE("A 2D texture fetch passes its offset to the fetch function", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.offset_x = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "REX_TEXTURE_FETCH(0), r0.xy, float2(0.5, 0.0));");
}

REX_TEST_CASE("A sampler with no table entry is named by its fetch slot", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.constant = 9;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "s9_Texture2DDescriptorIndex");
}

REX_TEST_CASE("A 3D and a cube texture fetch use their own tables", "[gpu][shader][hlsl]") {
  TexFetchFields volume;
  volume.dimension = 2;
  volume.destination = 1;
  TexFetchFields cube;
  cube.dimension = 3;
  cube.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(volume);
  program.AddBody(cube);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch3D(s0_Texture3DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xyz, float3(0.0, 0.0, 0.0));");
  CHECK_HAS(emitted.text,
            "r2.xyzw = tfetchCube(s0_TextureCubeDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xyz, float3(0.0, 0.0, 0.0));");
  CHECK_HAS(emitted.text, "(g_PushConstants.SharedConstants + 64)");
  CHECK_HAS(emitted.text, "(g_PushConstants.SharedConstants + 128)");
}

REX_TEST_CASE("A 3D fetch and a weights fetch pass the fetch constant of their slot",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 2;
  fetch.constant = 5;
  fetch.destination = 1;
  fetch.offset_z = 2;
  TexFetchFields weights = fetch;
  weights.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  program.AddBody(weights);
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch3DLod(s5_Texture3DDescriptorIndex, s5_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(5), r0.xyz, float3(0.0, 0.0, 1.0), 0.0);");
  CHECK_HAS(emitted.text,
            "r2.xyzw = getWeights3D(s5_Texture3DDescriptorIndex, s5_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(5), r0.xyz, float3(0.0, 0.0, 1.0));");
}

REX_TEST_CASE("A layout without the fetch constants refuses a shader with a texture fetch",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  std::erase_if(layout.shared_constants, [](const rex::xenos::SharedConstant& constant) {
    return constant.name == rex::xenos::kTextureFetchConstantsName;
  });
  TexFetchFields volume;
  volume.dimension = 2;
  TexFetchFields flat;
  for (const TexFetchFields& fetch : {volume, flat}) {
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(fetch);
    const Emitted refused = Emit(program, Pixel(), layout);
    CHECK_FALSE(refused.ok);
    CHECK_HAS(refused.error, "the layout has no shared constant g_TextureFetchConstants");
  }

  Program no_fetch;
  no_fetch.Add(Exec(0, 1, Sequence({false}), true));
  no_fetch.AddBody(VectorOp(AluVectorOpcode::kAdd));
  CHECK(Emit(no_fetch, Pixel(), layout).ok);
}

REX_TEST_CASE("A fetch from a slot past the rows of the fetch constants is refused",
              "[gpu][shader][hlsl]") {
  ShaderBindingLayout layout = MakeReferenceLayout();
  layout.descriptor_table_bytes = 128;
  TexFetchFields fetch;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  for (rex::xenos::SharedConstant& constant : layout.shared_constants) {
    if (constant.name == rex::xenos::kTextureFetchConstantsName) {
      constant.count = 6;
      constant.offset = 512;
    }
  }
  fetch.constant = 3;
  Program inside;
  inside.Add(Exec(0, 1, Sequence({true}), true));
  inside.AddBody(fetch);
  CHECK(Emit(inside, Pixel(), layout).ok);
  fetch.constant = 4;
  Program past;
  past.Add(Exec(0, 1, Sequence({true}), true));
  past.AddBody(fetch);
  const Emitted refused = Emit(past, Pixel(), layout);
  CHECK_FALSE(refused.ok);
  CHECK(refused.error ==
        "texture fetch from fetch constant 4, the shared constant g_TextureFetchConstants holds 4 "
        "slots");
}

REX_TEST_CASE("The 3D fetch of the reference header reads the 2D array heap for a stacked texture",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_STATEMENT(header,
                  "Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, "
                  "space4);");
  CHECK_STATEMENT(header,
                  "return float3(texCoord.xy + offset.xy / dimensions.xy, "
                  "floor(texCoord.z * dimensions.z + offset.z));");
  struct Case {
    const char* signature;
    const char* stacked;
    const char* volume;
  };
  const Case cases[] = {
      {"float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
       "rexTextureFetch fetch, float3 texCoord, float3 offset)",
       "return layers.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)));",
       "return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / "
       "getTexture3DDimensions(texture));"},
      {"float4 tfetch3DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
       "rexTextureFetch fetch, float3 texCoord, float3 offset, float lod)",
       "return layers.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), lod);",
       "return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + "
       "offset / getTexture3DDimensions(texture), lod);"},
      {"float4 tfetch3DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
       "rexTextureFetch fetch, float3 texCoord, float3 offset, float bias)",
       "return layers.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], "
       "getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), bias);",
       "return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + "
       "offset / getTexture3DDimensions(texture), bias);"},
  };
  const std::string_view layers =
      "Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];";
  const std::string_view volume =
      "Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];";
  for (const Case& test : cases) {
    INFO(test.signature);
    CHECK(InOrder(header, {test.signature, "if (rexGetTextureDimension(fetch) != 2u)", layers,
                           test.stacked, volume, test.volume}));
  }
  const std::string_view weights_signature =
      "float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, "
      "rexTextureFetch fetch, float3 texCoord, float3 offset)";
  const std::string_view stacked_dimensions =
      "dimensions = "
      "getTexture2DArrayDimensions(g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex]);";
  const std::string_view volume_dimensions =
      "dimensions = getTexture3DDimensions(g_Texture3DDescriptorHeap[resourceDescriptorIndex]);";
  CHECK(InOrder(header, {weights_signature, "if (rexGetTextureDimension(fetch) != 2u)",
                         stacked_dimensions, volume_dimensions}));
}

REX_TEST_CASE("A weights fetch reads the filter weights", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = getWeights2D(s0_Texture2DDescriptorIndex");
}

REX_TEST_CASE("A texture fetch result swizzle writes constants and keeps components",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.destination_swizzle = FetchSwizzle(kW, kFetchKeep, kFetchZero, kFetchOne);
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.x = tfetch2D(s0_Texture2DDescriptorIndex");
  CHECK_HAS(emitted.text, ").w;");
  CHECK_HAS(emitted.text, "r1.z = 0.0;");
  CHECK_HAS(emitted.text, "r1.w = 1.0;");
  CHECK_LACKS(emitted.text, "r1.y");
}

REX_TEST_CASE("A predicated texture fetch is wrapped in the predicate", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.predicated = true;
  fetch.predicate_condition = true;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "if (p0)");
}

REX_TEST_CASE("setTexLOD writes the LOD register that a register LOD fetch samples at",
              "[gpu][shader][hlsl]") {
  TexFetchFields set_lod;
  set_lod.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kSetTextureLOD);
  set_lod.source = 2;
  set_lod.source_swizzle = 0b11;
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.computed_lod = false;
  fetch.register_lod = true;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(set_lod);
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "float tfetchLOD = 0.0;");
  CHECK_HAS(emitted.text, "tfetchLOD = r2.w;");
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, "
            "float2(0.0, 0.0), tfetchLOD);");
}

REX_TEST_CASE("A register LOD fetch without setTexLOD declares and passes the LOD register",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.computed_lod = false;
  fetch.register_lod = true;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  for (const bool pixel : {true, false}) {
    const Emitted emitted = pixel ? Emit(program, Pixel()) : Emit(program);
    REQUIRE(emitted.ok);
    CHECK_HAS(emitted.text, "float tfetchLOD = 0.0;");
    CHECK_HAS(emitted.text,
              "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
              "REX_TEXTURE_FETCH(0), r0.xy, float2(0.0, 0.0), tfetchLOD);");
  }
}

REX_TEST_CASE("A computed LOD fetch adds the register LOD and the bias as a bias",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_lod = true;
  fetch.lod_bias = -8;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DBias(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, "
            "float2(0.0, 0.0), tfetchLOD + -0.5);");
}

REX_TEST_CASE("A vertex shader fetch with the computed LOD leaves the LOD register out",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.register_lod = true;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted vertex = Emit(program);
  REQUIRE(vertex.ok);
  CHECK_HAS(vertex.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, "
            "float2(0.0, 0.0), 1.0);");
  CHECK_LACKS(vertex.text, "tfetchLOD");

  const Emitted pixel = Emit(program, Pixel());
  REQUIRE(pixel.ok);
  CHECK_HAS(pixel.text,
            "r1.xyzw = tfetch2DBias(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, "
            "float2(0.0, 0.0), tfetchLOD + 1.0);");
}

REX_TEST_CASE("The reference header text of the weights holds the rounding term",
              "[gpu][shader][hlsl]") {
  const std::string header(rex::xenos::GetReferenceShaderHeader());
  CHECK_STATEMENT(header,
                  "float2 weights = frac(texCoord * getTexture2DDimensions(texture) + "
                  "(offset + (1.5 / 1024.0 - 0.5)));");
  CHECK_STATEMENT(
      header, "float3 weights = frac(texCoord * dimensions + (offset + (1.5 / 1024.0 - 0.5)));");
}

REX_TEST_CASE("A fetch without a register LOD or bias keeps the plain sample",
              "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex");
  CHECK_LACKS(emitted.text, "tfetchLOD");
}

REX_TEST_CASE("A vertex shader fetch samples at an explicit LOD", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.destination = 1;
  fetch.lod_bias = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(fetch);
  const Emitted emitted = Emit(program);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2DLod(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), r0.xy, "
            "float2(0.0, 0.0), 1.0);");
}

REX_TEST_CASE("A 1D texture fetch reads the 2D table at y zero", "[gpu][shader][hlsl]") {
  TexFetchFields fetch;
  fetch.dimension = 0;
  fetch.destination = 1;
  fetch.source_swizzle = 0b11;
  fetch.offset_x = 1;
  TexFetchFields weights = fetch;
  weights.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
  weights.destination = 2;
  Program program;
  program.Add(Exec(0, 2, Sequence({true, true}), true));
  program.AddBody(fetch);
  program.AddBody(weights);
  const Emitted emitted = Emit(program, Pixel());
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text,
            "r1.xyzw = tfetch2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), float2(r0.w, 0.0), float2(0.5, 0.0));");
  CHECK_HAS(emitted.text,
            "r2.xyzw = float4(getWeights2D(s0_Texture2DDescriptorIndex, s0_SamplerDescriptorIndex, "
            "REX_TEXTURE_FETCH(0), float2(r0.w, 0.0), float2(0.5, 0.0)).x, 0.0, 0.0, 0.0);");
}

REX_TEST_CASE("Texture fetches the back end cannot express are refused", "[gpu][shader][hlsl]") {
  struct Case {
    TexFetchFields fetch;
    const char* expected;
  };
  Case cases[3];
  cases[0].fetch.register_gradients = true;
  cases[0].expected = "texture fetch with register gradients";
  cases[1].fetch.unnormalized = true;
  cases[1].expected = "texture fetch with unnormalized coordinates";
  cases[2].fetch.opcode = static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  cases[2].expected = "texture fetch operation getCompTexLOD2D";
  for (const Case& test : cases) {
    INFO(test.expected);
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(test.fetch);
    const Emitted emitted = Emit(program, Pixel());
    CHECK_FALSE(emitted.ok);
    CHECK(emitted.error == test.expected);
  }
}

REX_TEST_CASE("A texture fetch with a filter override in the instruction is refused",
              "[gpu][shader][hlsl]") {
  struct Case {
    u32 TexFetchFields::* field;
    u32 value;
    const char* name;
  };
  const Case cases[] = {
      {&TexFetchFields::mag_filter, 0, "MagFilter"},
      {&TexFetchFields::min_filter, 1, "MinFilter"},
      {&TexFetchFields::mip_filter, 2, "MipFilter"},
      {&TexFetchFields::aniso_filter, 0, "AnisoFilter"},
      {&TexFetchFields::vol_mag_filter, 1, "VolMagFilter"},
      {&TexFetchFields::vol_min_filter, 0, "VolMinFilter"},
  };
  for (const u32 opcode : {static_cast<u32>(rex::xenos::ucode::FetchOpcode::kTextureFetch),
                           static_cast<u32>(rex::xenos::ucode::FetchOpcode::kGetTextureWeights)}) {
    for (const Case& test : cases) {
      INFO(test.name);
      TexFetchFields fetch;
      fetch.opcode = opcode;
      fetch.*test.field = test.value;
      Program program;
      program.Add(Exec(0, 1, Sequence({true}), true));
      program.AddBody(fetch);
      const Emitted emitted = Emit(program, Pixel());
      CHECK_FALSE(emitted.ok);
      CHECK(emitted.error == std::format("texture fetch with the filter override {} in the "
                                         "instruction",
                                         test.name));
    }
  }
  Program plain;
  plain.Add(Exec(0, 1, Sequence({true}), true));
  plain.AddBody(TexFetchFields{});
  CHECK(Emit(plain, Pixel()).ok);
}

REX_TEST_CASE("A texture fetch from a slot past the descriptor tables is refused",
              "[gpu][shader][hlsl]") {
  TexFetchFields last;
  last.constant = 15;
  Program fits;
  fits.Add(Exec(0, 1, Sequence({true}), true));
  fits.AddBody(last);
  CHECK(Emit(fits, Pixel()).ok);

  TexFetchFields past;
  past.constant = 16;
  Program program;
  program.Add(Exec(0, 1, Sequence({true}), true));
  program.AddBody(past);
  const Emitted emitted = Emit(program, Pixel());
  CHECK_FALSE(emitted.ok);
  CHECK_HAS(emitted.error, "fetch constant 16");
  CHECK_HAS(emitted.error, "slots 0 to 15");
}

namespace {

constexpr const char* kShadowFunction = "shadowCompare({texture}, {uv}, {ref})";

Fixture MakeShadowFixture() {
  Fixture fixture = Pixel();
  fixture.constants = {{"ShadowMap", ConstantRegisterSet::kSampler, 0, 1},
                       {"Mask", ConstantRegisterSet::kSampler, 1, 1}};
  return fixture;
}

/** A layout with one compare rule for the program on each of the registers. */
ShaderBindingLayout MakeShadowLayout(const Program& program,
                                     const std::vector<u32>& registers = {1}) {
  ShaderBindingLayout layout = MakeReferenceLayout();
  const u64 hash = GetShaderHashOf(program, MakeShadowFixture());
  for (const u32 register_index : registers) {
    layout.compare_fetch.push_back({{hash}, register_index, kShadowFunction, false});
  }
  return layout;
}

/** A fetch of the x component of the sampler of a fetch slot into a register. */
TexFetchFields TapFetch(u32 destination, u32 slot = 0) {
  TexFetchFields fetch;
  fetch.destination = destination;
  fetch.constant = slot;
  fetch.destination_swizzle = FetchSwizzle(kX, kFetchKeep, kFetchKeep, kFetchKeep);
  return fetch;
}

/** A greater-than compare of two registers into the x component of a register. */
Alu TapCompare(u32 destination, u32 tap, u32 ref) {
  Alu alu = VectorOp(AluVectorOpcode::kSgt, destination, 0b0001);
  alu.src1_register = tap;
  alu.src2_register = ref;
  return alu;
}

}  // namespace

REX_TEST_CASE("A compare of taps of a rule register becomes the rule function",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_STATEMENT(emitted.text, "compareUV0[0] = r0.xy;");
  CHECK_STATEMENT(emitted.text,
                  "v = float4(shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], "
                  "r3.x), 0.0, 0.0, 0.0);");
  CHECK_STATEMENT(emitted.text, "float2 compareUV0[8] = (float2[8])0;");
  CHECK_LACKS(emitted.text, "r1 > r3");
  REQUIRE(report.compare_fetch.size() == 1);
  CHECK(report.compare_fetch[0] == 1);
  CHECK(report.compare_fetch_skipped[0] == 0);
}

REX_TEST_CASE("The coordinate is saved before the fetch that overwrites its register",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(0));
  program.AddBody(TapCompare(2, 0, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program, {0}), report);
  REQUIRE(emitted.ok);
  const size_t save = emitted.text.find("compareUV0[0] = r0.xy;");
  const size_t fetch = emitted.text.find("r0.x = tfetch2D(ShadowMap_Texture2DDescriptorIndex");
  REQUIRE(save != std::string::npos);
  REQUIRE(fetch != std::string::npos);
  CHECK(save < fetch);
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A write to the tap register forgets the tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(VectorOp(AluVectorOpcode::kAdd, 1, 0b0001));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A fetch into another register or with an offset or a predicate is not a tap",
              "[gpu][shader][hlsl]") {
  TexFetchFields other = TapFetch(1, 1);
  TexFetchFields offset = TapFetch(4);
  offset.offset_x = 1;
  TexFetchFields predicated = TapFetch(5);
  predicated.predicated = true;
  Program program;
  program.Add(Exec(0, 6, Sequence({true, true, true, false, false, false}), true));
  program.AddBody(other);
  program.AddBody(offset);
  program.AddBody(predicated);
  program.AddBody(TapCompare(10, 1, 3));
  program.AddBody(TapCompare(11, 4, 3));
  program.AddBody(TapCompare(12, 5, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program, {4, 5}), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_LACKS(emitted.text, "compareUV0");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A rule listing other shaders rewrites nothing", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  ShaderBindingLayout layout = MakeShadowLayout(program);
  layout.compare_fetch[0].shaders[0] ^= 1;
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted = EmitRules(program, MakeShadowFixture(), layout, report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A compare of a value that is not a tap is emitted as it is", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 7, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_HAS(emitted.text, "v = float4(r7 > r3);");
}

REX_TEST_CASE("A compare whose result overwrites a source is emitted as it is",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(1, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A rule stores at most eight fetches in a shader", "[gpu][shader][hlsl]") {
  Program program;
  for (u32 i = 0; i < 3; ++i) {
    program.Add(Exec(i * 6, 6, Sequence({true, false, true, false, true, false}), i == 2));
  }
  for (u32 i = 0; i < 9; ++i) {
    program.AddBody(TapFetch(1));
    program.AddBody(TapCompare(11 + i, 1, 10));
  }
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK(HLSLShaderTranslator::kMaxCompareTaps == 8);
  CHECK_HAS(emitted.text, "compareUV0[7] = r0.xy;");
  CHECK_LACKS(emitted.text, "compareUV0[8] = r0.xy;");
  CHECK_HAS(emitted.text, "compareUV0[7], r10.x)");
  CHECK_HAS(emitted.text, "v = float4(r1 > r10);");
  CHECK(report.compare_fetch[0] == 8);
  CHECK(report.compare_fetch_skipped[0] == 1);
}

REX_TEST_CASE("A tap fetched under a bool constant is used by a later block with the same test",
              "[gpu][shader][hlsl]") {
  Program program;
  program.Add(CondExec(5, true, 0, 1, Sequence({true})));
  program.Add(CondExec(5, true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A tap is not used by a block under another bool constant or the other polarity",
              "[gpu][shader][hlsl]") {
  Program other_constant;
  other_constant.Add(CondExec(5, true, 0, 1, Sequence({true})));
  other_constant.Add(CondExec(6, true, 1, 1, Sequence({false}), true));
  other_constant.AddBody(TapFetch(1));
  other_constant.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted constant_emitted =
      EmitRules(other_constant, MakeShadowFixture(), MakeShadowLayout(other_constant), report);
  REQUIRE(constant_emitted.ok);
  CHECK_LACKS(constant_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);

  Program other_polarity;
  other_polarity.Add(CondExec(5, true, 0, 1, Sequence({true})));
  other_polarity.Add(CondExec(5, false, 1, 1, Sequence({false}), true));
  other_polarity.AddBody(TapFetch(1));
  other_polarity.AddBody(TapCompare(2, 1, 3));
  const Emitted polarity_emitted =
      EmitRules(other_polarity, MakeShadowFixture(), MakeShadowLayout(other_polarity), report);
  REQUIRE(polarity_emitted.ok);
  CHECK_LACKS(polarity_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);

  Program unconditional;
  unconditional.Add(CondExec(5, true, 0, 1, Sequence({true})));
  unconditional.Add(Exec(1, 1, Sequence({false}), true));
  unconditional.AddBody(TapFetch(1));
  unconditional.AddBody(TapCompare(2, 1, 3));
  const Emitted unconditional_emitted =
      EmitRules(unconditional, MakeShadowFixture(), MakeShadowLayout(unconditional), report);
  REQUIRE(unconditional_emitted.ok);
  CHECK_LACKS(unconditional_emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("An unconditional tap is used inside a conditional block", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(CondExec(5, true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("A fetch under the predicate stores no tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(PredExec(true, 0, 1, Sequence({true})));
  program.Add(PredExec(true, 1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK_LACKS(emitted.text, "compareUV0");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A jump between the fetch and the compare forgets the tap", "[gpu][shader][hlsl]") {
  Program program;
  program.Add(Exec(0, 1, Sequence({true})));
  program.Add(Jump(3, false, false, 7, true));
  program.Add(Exec(1, 1, Sequence({false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitRules(program, MakeShadowFixture(), MakeShadowLayout(program), report);
  REQUIRE(emitted.ok);
  CHECK_LACKS(emitted.text, "shadowCompare(");
  CHECK(report.compare_fetch[0] == 0);
}

REX_TEST_CASE("A trimmed shader keeps the fetch whose value a compare rewrite reads",
              "[gpu][shader][hlsl]") {
  Alu colour = VectorOp(AluVectorOpcode::kAdd, 0);
  colour.export_data = true;
  colour.src1_register = 2;
  colour.src2_register = 2;
  Program program;
  program.Add(Exec(0, 3, Sequence({true, false, false}), true));
  program.AddBody(TapFetch(1));
  program.AddBody(TapCompare(2, 1, 3));
  program.AddBody(colour);
  HLSLShaderTranslator::RuleReport report;
  const Emitted emitted =
      EmitWith(program, MakeShadowFixture(), MakeShadowLayout(program), &report);
  REQUIRE(emitted.ok);
  CHECK_HAS(emitted.text, "compareUV0[0] = r0.xy;");
  CHECK_HAS(emitted.text, "shadowCompare(ShadowMap_Texture2DDescriptorIndex, compareUV0[0], r3.x)");
  CHECK(report.compare_fetch[0] == 1);
}

REX_TEST_CASE("No translated texture fetch calls the tap fetch functions of the reference header",
              "[gpu][shader][hlsl]") {
  for (rex::u32 dimension = 0; dimension < 4; ++dimension) {
    CAPTURE(dimension);
    TexFetchFields fetch;
    fetch.dimension = dimension;
    fetch.destination = 1;
    Program program;
    program.Add(Exec(0, 1, Sequence({true}), true));
    program.AddBody(fetch);
    const Emitted emitted = Emit(program, Pixel());
    REQUIRE(emitted.ok);
    CHECK(emitted.text.find("tfetch") != std::string::npos);
    CHECK(emitted.text.find("rexFetchPoint2D") == std::string::npos);
    CHECK(emitted.text.find("rexFetchBilinear2D8888") == std::string::npos);
    CHECK(emitted.text.find("rexDecodeTexel") == std::string::npos);
  }
}
