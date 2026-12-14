/**
 * @file        tests/unit/gpu/guest_pixel_snap_test.cpp
 * @brief       Screen-aligned primitive edges moved to guest pixel boundaries at resolution scale.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <cmath>
#include <unordered_map>
#include <vector>

#include <SPIRV/GLSL.std.450.h>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/pipeline/shader/spirv_guest_pixel_snap.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

using rex::f32;
using rex::i32;
using rex::u32;
using rex::gpu::GetGuestPixelSnapConstants;
using rex::gpu::GuestPixelSnapConstants;
using rex::gpu::GuestPixelSnapSPIRVConstants;
using rex::gpu::SPIRVBuilder;
using rex::gpu::SPIRVGuestPixelSnap;

namespace {

using Float4 = std::array<f32, 4>;

/** PA_SU_VTX_CNTL with the D3D pixel center and a quantization mode. */
rex::xenos::reg::PA_SU_VTX_CNTL MakeVertexControl(
    bool d3d_pixel_center = true,
    rex::xenos::VertexQuantization quantization = rex::xenos::VertexQuantization::k_1_16th) {
  rex::xenos::reg::PA_SU_VTX_CNTL vtx_cntl;
  vtx_cntl.value = 0;
  vtx_cntl.pix_center =
      d3d_pixel_center ? rex::xenos::PixelCenter::kD3DZero : rex::xenos::PixelCenter::kOGLHalf;
  vtx_cntl.quant_mode = quantization;
  return vtx_cntl;
}

/** Snap constants of a guest viewport, in guest pixels, at a resolution scale. */
GuestPixelSnapConstants GetViewportConstants(
    i32 x, i32 y, u32 width, u32 height, u32 scale, bool half_pixel_offset = true,
    rex::xenos::reg::PA_SU_VTX_CNTL vtx_cntl = MakeVertexControl()) {
  const i32 offset[2] = {x * i32(scale), y * i32(scale)};
  const u32 extent[2] = {width * scale, height * scale};
  return GetGuestPixelSnapConstants(offset, extent, scale, scale, vtx_cntl, half_pixel_offset);
}

/** The result of the snap model of one primitive. */
struct ModelSnap {
  bool snap;
  std::array<Float4, 4> positions;
  std::array<std::array<f32, 2>, 4> ndc_deltas;
  std::array<f32, 2> edge_01;
  std::array<f32, 2> edge_02;
  f32 determinant;
};

/**
 * CPU model of SPIRVGuestPixelSnap, one float operation per statement so nothing is fused, as the
 * shader does with NoContraction.
 */
ModelSnap RunModel(const GuestPixelSnapConstants& constants, const std::vector<Float4>& positions) {
  const u32 vertex_count = u32(positions.size());
  ModelSnap model = {};
  std::array<std::array<f32, 2>, 4> ndc = {};
  std::array<std::array<f32, 2>, 4> quantized = {};
  std::array<std::array<f32, 2>, 4> snapped_ndc = {};
  const f32 first_pixel_bias = constants.center_offset - 0.5f;
  for (u32 i = 0; i < vertex_count; ++i) {
    for (u32 j = 0; j < 2; ++j) {
      ndc[i][j] = positions[i][j] / positions[i][3];
      f32 guest_scaled = ndc[i][j] * constants.ndc_to_guest_scale[j];
      f32 guest = guest_scaled + constants.ndc_to_guest_offset[j];
      f32 centered = guest - constants.center_offset;
      f32 steps = centered * constants.quantization;
      f32 rounded = std::nearbyint(steps);
      quantized[i][j] = rounded / constants.quantization;
      f32 biased = quantized[i][j] + first_pixel_bias;
      f32 first_pixel = std::ceil(biased);
      f32 snapped_guest = first_pixel - constants.ndc_to_guest_offset[j];
      snapped_ndc[i][j] = snapped_guest / constants.ndc_to_guest_scale[j];
      model.ndc_deltas[i][j] = snapped_ndc[i][j] - ndc[i][j];
    }
  }
  bool edge_along_x = false, edge_along_y = false;
  for (u32 i = 0; i < 3; ++i) {
    u32 a = i ? i - 1 : 0;
    u32 b = i ? 2 : 1;
    bool x_equal = quantized[a][0] == quantized[b][0];
    bool y_equal = quantized[a][1] == quantized[b][1];
    edge_along_x |= y_equal && !x_equal;
    edge_along_y |= x_equal && !y_equal;
  }
  for (u32 i = 0; i < 2; ++i) {
    model.edge_01[i] = ndc[1][i] - ndc[0][i];
    model.edge_02[i] = ndc[2][i] - ndc[0][i];
  }
  f32 cross_a = model.edge_01[0] * model.edge_02[1];
  f32 cross_b = model.edge_02[0] * model.edge_01[1];
  model.determinant = cross_a - cross_b;
  const f32 w0 = positions[0][3];
  model.snap = constants.ndc_to_guest_scale[0] != 0.0f && edge_along_x && edge_along_y &&
               model.determinant != 0.0f && positions[1][3] == w0 && positions[2][3] == w0 &&
               w0 > 0.0f;
  if (vertex_count > 3) {
    auto same = [&](u32 a, u32 b, u32 axis) { return quantized[a][axis] == quantized[b][axis]; };
    model.snap = model.snap &&
                 ((same(3, 1, 0) && same(3, 2, 1)) || (same(3, 2, 0) && same(3, 1, 1))) &&
                 positions[3][3] == w0;
  }
  for (u32 i = 0; i < vertex_count; ++i) {
    model.positions[i] = positions[i];
  }
  if (model.snap) {
    std::array<f32, 4> z = {};
    for (u32 i = 0; i < vertex_count; ++i) {
      z[i] = positions[i][2];
    }
    f32 z_01 = z[1] - z[0];
    f32 z_02 = z[2] - z[0];
    f32 gx_a = z_01 * model.edge_02[1];
    f32 gx_b = z_02 * model.edge_01[1];
    f32 gx_d = gx_a - gx_b;
    f32 gradient_x = gx_d / model.determinant;
    f32 gy_a = z_02 * model.edge_01[0];
    f32 gy_b = z_01 * model.edge_02[0];
    f32 gy_d = gy_a - gy_b;
    f32 gradient_y = gy_d / model.determinant;
    for (u32 i = 0; i < vertex_count; ++i) {
      f32 dx = gradient_x * model.ndc_deltas[i][0];
      f32 z_dx = z[i] + dx;
      f32 dy = gradient_y * model.ndc_deltas[i][1];
      model.positions[i] = {snapped_ndc[i][0] * positions[i][3],
                            snapped_ndc[i][1] * positions[i][3], z_dx + dy, positions[i][3]};
    }
  }
  return model;
}

/** Model of SPIRVGuestPixelSnap::SnapValues for a scalar. */
std::array<f32, 4> ModelSnapValues(const ModelSnap& model, std::array<f32, 4> values,
                                   u32 vertex_count) {
  if (!model.snap) {
    return values;
  }
  f32 v_01 = values[1] - values[0];
  f32 v_02 = values[2] - values[0];
  f32 gx_a = v_01 * model.edge_02[1];
  f32 gx_b = v_02 * model.edge_01[1];
  f32 gx_d = gx_a - gx_b;
  f32 gradient_x = gx_d / model.determinant;
  f32 gy_a = v_02 * model.edge_01[0];
  f32 gy_b = v_01 * model.edge_02[0];
  f32 gy_d = gy_a - gy_b;
  f32 gradient_y = gy_d / model.determinant;
  for (u32 i = 0; i < vertex_count; ++i) {
    f32 dx = gradient_x * model.ndc_deltas[i][0];
    f32 v_dx = values[i] + dx;
    f32 dy = gradient_y * model.ndc_deltas[i][1];
    values[i] = v_dx + dy;
  }
  return values;
}

/** Clip space position of a guest pixel position, with the half pixel offset, at W. */
Float4 GuestToClip(const GuestPixelSnapConstants& c, f32 x, f32 y, f32 z = 0.5f, f32 w = 1.0f) {
  f32 ndc_x = (x - c.ndc_to_guest_offset[0]) / c.ndc_to_guest_scale[0];
  f32 ndc_y = (y - c.ndc_to_guest_offset[1]) / c.ndc_to_guest_scale[1];
  return {ndc_x * w, ndc_y * w, z * w, w};
}

/** A host viewport transform of an NDC, in host pixels. */
f32 NDCToHost(f32 ndc, i32 offset, u32 extent) {
  return (ndc + 1.0f) * 0.5f * f32(extent) + f32(offset);
}

/** Builder that evaluates float, vector and bool expressions of constants. */
class EvaluatingBuilder : public SPIRVBuilder {
 public:
  EvaluatingBuilder() : SPIRVBuilder(spv::Spv_1_0, 0, nullptr) {
    makeEntryPoint("main");
    glsl_std_450_ = import("GLSL.std.450");
  }

  spv::Id GetGLSLStd450() const { return glsl_std_450_; }

  spv::Id MakeFloat4(const Float4& value) {
    spv::Id type = makeVectorType(makeFloatType(32), 4);
    std::vector<spv::Id> components;
    for (f32 component : value) {
      components.push_back(makeFloatConstant(component));
    }
    return makeCompositeConstant(type, components);
  }
  spv::Id MakeFloat2(f32 x, f32 y) {
    spv::Id type = makeVectorType(makeFloatType(32), 2);
    return makeCompositeConstant(type, {makeFloatConstant(x), makeFloatConstant(y)});
  }

  /** Floats, or bools as 0 and 1, of a result. */
  std::vector<f32> Evaluate(spv::Id id) {
    if (auto it = cache_.find(id); it != cache_.end()) {
      return it->second;
    }
    const spv::Instruction& instruction = *module.getInstruction(id);
    std::vector<f32> result;
    auto operand = [&](int index) { return Evaluate(instruction.getIdOperand(index)); };
    auto binary = [&](auto op) {
      std::vector<f32> a = operand(0), b = operand(1);
      REQUIRE(a.size() == b.size());
      for (size_t i = 0; i < a.size(); ++i) {
        result.push_back(op(a[i], b[i]));
      }
    };
    switch (instruction.getOpCode()) {
      case spv::OpConstant:
        result.push_back(std::bit_cast<f32>(instruction.getImmediateOperand(0)));
        break;
      case spv::OpConstantTrue:
        result.push_back(1.0f);
        break;
      case spv::OpConstantFalse:
        result.push_back(0.0f);
        break;
      case spv::OpConstantComposite:
      case spv::OpCompositeConstruct:
        for (int i = 0; i < instruction.getNumOperands(); ++i) {
          std::vector<f32> part = operand(i);
          result.insert(result.end(), part.begin(), part.end());
        }
        break;
      case spv::OpCompositeExtract:
        result.push_back(operand(0).at(instruction.getImmediateOperand(1)));
        break;
      case spv::OpVectorShuffle: {
        std::vector<f32> a = operand(0), b = operand(1);
        for (int i = 2; i < instruction.getNumOperands(); ++i) {
          u32 index = instruction.getImmediateOperand(i);
          result.push_back(index < a.size() ? a[index] : b.at(index - a.size()));
        }
      } break;
      case spv::OpFAdd:
        binary([](f32 a, f32 b) { return a + b; });
        break;
      case spv::OpFSub:
        binary([](f32 a, f32 b) { return a - b; });
        break;
      case spv::OpFMul:
        binary([](f32 a, f32 b) { return a * b; });
        break;
      case spv::OpFDiv:
        binary([](f32 a, f32 b) { return a / b; });
        break;
      case spv::OpFOrdEqual:
        binary([](f32 a, f32 b) { return f32(a == b); });
        break;
      case spv::OpFOrdNotEqual:
        binary([](f32 a, f32 b) { return f32(a == a && b == b && a != b); });
        break;
      case spv::OpFOrdGreaterThan:
        binary([](f32 a, f32 b) { return f32(a > b); });
        break;
      case spv::OpLogicalAnd:
        binary([](f32 a, f32 b) { return f32(a != 0.0f && b != 0.0f); });
        break;
      case spv::OpLogicalOr:
        binary([](f32 a, f32 b) { return f32(a != 0.0f || b != 0.0f); });
        break;
      case spv::OpLogicalNot:
        for (f32 value : operand(0)) {
          result.push_back(f32(value == 0.0f));
        }
        break;
      case spv::OpSelect: {
        std::vector<f32> condition = operand(0), a = operand(1), b = operand(2);
        for (size_t i = 0; i < a.size(); ++i) {
          result.push_back(condition[condition.size() > 1 ? i : 0] != 0.0f ? a[i] : b[i]);
        }
      } break;
      case spv::OpExtInst: {
        REQUIRE(instruction.getIdOperand(0) == glsl_std_450_);
        u32 entry = instruction.getImmediateOperand(1);
        for (f32 value : operand(2)) {
          if (entry == GLSLstd450RoundEven) {
            result.push_back(std::nearbyint(value));
          } else if (entry == GLSLstd450Ceil) {
            result.push_back(std::ceil(value));
          } else {
            FAIL("unexpected GLSL.std.450 instruction " << entry);
          }
        }
      } break;
      default:
        FAIL("unexpected opcode " << instruction.getOpCode());
    }
    cache_.emplace(id, result);
    return result;
  }

 private:
  spv::Id glsl_std_450_;
  std::unordered_map<spv::Id, std::vector<f32>> cache_;
};

/** Evaluates SPIRVGuestPixelSnap on constant positions and one scalar value per vertex. */
struct SPIRVSnapResult {
  bool snap;
  std::vector<Float4> positions;
  std::vector<f32> values;
};
SPIRVSnapResult RunSPIRV(const GuestPixelSnapConstants& c, const std::vector<Float4>& positions,
                         const std::vector<f32>& values) {
  EvaluatingBuilder builder;
  GuestPixelSnapSPIRVConstants spirv_constants;
  spirv_constants.ndc_to_guest_scale =
      builder.MakeFloat2(c.ndc_to_guest_scale[0], c.ndc_to_guest_scale[1]);
  spirv_constants.ndc_to_guest_offset =
      builder.MakeFloat2(c.ndc_to_guest_offset[0], c.ndc_to_guest_offset[1]);
  spirv_constants.quantization = builder.makeFloatConstant(c.quantization);
  spirv_constants.center_offset = builder.makeFloatConstant(c.center_offset);
  std::array<spv::Id, 4> position_ids = {};
  std::array<spv::Id, 4> value_ids = {};
  for (size_t i = 0; i < positions.size(); ++i) {
    position_ids[i] = builder.MakeFloat4(positions[i]);
    value_ids[i] = builder.makeFloatConstant(values[i]);
  }
  SPIRVGuestPixelSnap snap(builder, builder.GetGLSLStd450(), spirv_constants, u32(positions.size()),
                           position_ids);
  snap.SnapValues(builder.makeFloatType(32), value_ids);
  SPIRVSnapResult result;
  result.snap = builder.Evaluate(snap.GetSnap()).at(0) != 0.0f;
  for (size_t i = 0; i < positions.size(); ++i) {
    std::vector<f32> position = builder.Evaluate(snap.GetPosition(u32(i)));
    REQUIRE(position.size() == 4);
    result.positions.push_back({position[0], position[1], position[2], position[3]});
    result.values.push_back(builder.Evaluate(value_ids[i]).at(0));
  }
  return result;
}

/** A guest rectangle strip UL, UR, LL, LR at whole guest pixels with the half pixel offset. */
std::vector<Float4> RectangleStrip(const GuestPixelSnapConstants& c, f32 left, f32 top, f32 right,
                                   f32 bottom, f32 w = 1.0f) {
  return {GuestToClip(c, left, top, 0.25f, w), GuestToClip(c, right, top, 0.5f, w),
          GuestToClip(c, left, bottom, 0.375f, w), GuestToClip(c, right, bottom, 0.625f, w)};
}

/** Count of a GLSL.std.450 instruction in the module. */
u32 CountGLSLStd450(const std::vector<u32>& words, u32 instruction) {
  u32 count = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    count +=
        (words[i] & 0xFFFFu) == spv::OpExtInst && word_count >= 5 && words[i + 4] == instruction;
    i += word_count;
  }
  return count;
}

void CheckSPIRVMatchesModel(const GuestPixelSnapConstants& c, const std::vector<Float4>& positions,
                            const std::vector<f32>& values) {
  const ModelSnap model = RunModel(c, positions);
  std::array<f32, 4> model_values = {};
  for (size_t i = 0; i < values.size(); ++i) {
    model_values[i] = values[i];
  }
  model_values = ModelSnapValues(model, model_values, u32(positions.size()));
  const SPIRVSnapResult spirv = RunSPIRV(c, positions, values);
  CHECK(spirv.snap == model.snap);
  for (size_t i = 0; i < positions.size(); ++i) {
    CAPTURE(i);
    for (u32 j = 0; j < 4; ++j) {
      CHECK(std::bit_cast<u32>(spirv.positions[i][j]) == std::bit_cast<u32>(model.positions[i][j]));
    }
    CHECK(std::bit_cast<u32>(spirv.values[i]) == std::bit_cast<u32>(model_values[i]));
  }
}

/** Runs the model and the SPIR-V snap, which must agree bit for bit, and returns the model. */
ModelSnap Snap(const GuestPixelSnapConstants& c, const std::vector<Float4>& positions) {
  CheckSPIRVMatchesModel(c, positions, std::vector<f32>(positions.size(), 0.25f));
  return RunModel(c, positions);
}

}  // namespace

REX_TEST_CASE("Guest pixel snap constants map the NDC to guest pixels of the scaled viewport",
              "[gpu]") {
  for (u32 scale = 2; scale <= 3; ++scale) {
    CAPTURE(scale);
    const GuestPixelSnapConstants c = GetViewportConstants(64, 32, 1024, 512, scale);
    CHECK(c.ndc_to_guest_scale[0] == 512.0f);
    CHECK(c.ndc_to_guest_scale[1] == 256.0f);
    CHECK(c.ndc_to_guest_offset[0] == 576.0f);
    CHECK(c.ndc_to_guest_offset[1] == 288.0f);
    CHECK(c.quantization == 16.0f);
    CHECK(c.center_offset == 0.5f);
  }
  // Scale 1 does not snap.
  const GuestPixelSnapConstants unscaled = GetViewportConstants(64, 32, 1024, 512, 1);
  CHECK(unscaled.ndc_to_guest_scale[0] == 0.0f);
  CHECK(unscaled.ndc_to_guest_offset[0] == 0.0f);
  CHECK(unscaled.quantization == 0.0f);
  CHECK(unscaled.center_offset == 0.0f);
  // Without the half pixel offset, or with the OpenGL pixel center, the center is 0.
  CHECK(GetViewportConstants(0, 0, 1024, 512, 2, false).center_offset == 0.0f);
  CHECK(GetViewportConstants(0, 0, 1024, 512, 2, true, MakeVertexControl(false)).center_offset ==
        0.0f);
  // One quantization step per pixel at k_1.
  CHECK(GetViewportConstants(0, 0, 1024, 512, 2, true,
                             MakeVertexControl(true, rex::xenos::VertexQuantization::k_1))
            .quantization == 1.0f);
}

REX_TEST_CASE("A snapped rectangle covers whole guest pixels at resolution scales 1 to 3",
              "[gpu]") {
  // Guest pixels 256 to 767 by 128 to 383 of a 1024x512 viewport.
  for (u32 scale = 1; scale <= 3; ++scale) {
    CAPTURE(scale);
    const GuestPixelSnapConstants c = GetViewportConstants(0, 0, 1024, 512, scale);
    // At scale 1 the strip is placed with the scale 2 mapping, which is the same in guest pixels.
    const GuestPixelSnapConstants placement = GetViewportConstants(0, 0, 1024, 512, 2);
    const std::vector<Float4> strip = RectangleStrip(placement, 256.5f, 128.5f, 768.5f, 384.5f);
    const ModelSnap model = Snap(c, strip);
    CHECK(model.snap == (scale > 1));
    const ModelSnap unsnapped = Snap(GuestPixelSnapConstants{}, strip);
    CHECK_FALSE(unsnapped.snap);
    // The host pixels whose centers are inside, by the top-left rule.
    auto first_host_pixel = [&](f32 ndc, u32 extent) {
      return i32(std::ceil(NDCToHost(ndc, 0, extent * scale) - 0.5f));
    };
    const ModelSnap& drawn = scale > 1 ? model : unsnapped;
    if (scale > 1) {
      CHECK(drawn.positions[0][0] == -0.5f);
      CHECK(drawn.positions[0][1] == -0.5f);
      CHECK(drawn.positions[3][0] == 0.5f);
      CHECK(drawn.positions[3][1] == 0.5f);
    }
    CHECK(first_host_pixel(drawn.positions[0][0], 1024) == i32(256 * scale));
    CHECK(first_host_pixel(drawn.positions[0][1], 512) == i32(128 * scale));
    CHECK(first_host_pixel(drawn.positions[3][0], 1024) == i32(768 * scale));
    CHECK(first_host_pixel(drawn.positions[3][1], 512) == i32(384 * scale));
    // Unsnapped, the first host row and column of the first guest pixel are skipped and the first
    // ones of the guest pixel past the end are drawn.
    const i32 skipped = scale > 1 ? 1 : 0;
    CHECK(first_host_pixel(unsnapped.positions[0][0], 1024) == i32(256 * scale) + skipped);
    CHECK(first_host_pixel(unsnapped.positions[3][1], 512) == i32(384 * scale) + skipped);
  }
}

REX_TEST_CASE("Snapped rectangle values stay the same at every point", "[gpu]") {
  const GuestPixelSnapConstants c = GetViewportConstants(0, 0, 1024, 512, 2);
  const std::vector<Float4> strip = RectangleStrip(c, 256.5f, 128.5f, 768.5f, 384.5f);
  const ModelSnap model = Snap(c, strip);
  REQUIRE(model.snap);
  // A texture coordinate from 0 to 1 across the rectangle moves half a guest pixel out.
  CheckSPIRVMatchesModel(c, strip, {0.0f, 1.0f, 0.0f, 1.0f});
  CheckSPIRVMatchesModel(c, strip, {0.0f, 0.0f, 1.0f, 1.0f});
  const std::array<f32, 4> u = ModelSnapValues(model, {0.0f, 1.0f, 0.0f, 1.0f}, 4);
  CHECK(u[0] == -1.0f / 1024.0f);
  CHECK(u[1] == 1.0f - 1.0f / 1024.0f);
  CHECK(u[2] == -1.0f / 1024.0f);
  CHECK(u[3] == 1.0f - 1.0f / 1024.0f);
  const std::array<f32, 4> v = ModelSnapValues(model, {0.0f, 0.0f, 1.0f, 1.0f}, 4);
  CHECK(v[0] == -1.0f / 512.0f);
  CHECK(v[2] == 1.0f - 1.0f / 512.0f);
  // Depth too, from 0.25 at the top left by 0.25 across and 0.125 down.
  CHECK(model.positions[0][2] == 0.25f - 0.25f / 1024.0f - 0.125f / 512.0f);
  CHECK(model.positions[3][2] == 0.625f - 0.25f / 1024.0f - 0.125f / 512.0f);
}

REX_TEST_CASE("Rectangle snapping keeps W and needs screen-aligned edges and equal W", "[gpu]") {
  const GuestPixelSnapConstants c = GetViewportConstants(0, 0, 1024, 512, 3);
  // W of 2 snaps to the same NDC.
  const ModelSnap w2 = Snap(c, RectangleStrip(c, 256.5f, 128.5f, 768.5f, 384.5f, 2.0f));
  REQUIRE(w2.snap);
  CHECK(w2.positions[0][0] == -1.0f);
  CHECK(w2.positions[0][3] == 2.0f);
  // Differing W.
  std::vector<Float4> strip = RectangleStrip(c, 256.5f, 128.5f, 768.5f, 384.5f);
  strip[1] = GuestToClip(c, 768.5f, 128.5f, 0.5f, 2.0f);
  CHECK_FALSE(Snap(c, strip).snap);
  // A rotated quad.
  CHECK_FALSE(Snap(c, {GuestToClip(c, 300.5f, 100.5f), GuestToClip(c, 400.5f, 150.5f),
                       GuestToClip(c, 250.5f, 200.5f), GuestToClip(c, 350.5f, 250.5f)})
                  .snap);
  // A fourth vertex that does not complete the rectangle.
  strip = RectangleStrip(c, 256.5f, 128.5f, 768.5f, 384.5f);
  strip[3] = GuestToClip(c, 700.5f, 384.5f);
  CHECK_FALSE(Snap(c, strip).snap);
  // Without it, the right triangle snaps.
  strip.pop_back();
  CHECK(Snap(c, strip).snap);
  // Negative W.
  CHECK_FALSE(Snap(c, RectangleStrip(c, 256.5f, 128.5f, 768.5f, 384.5f, -1.0f)).snap);
}

REX_TEST_CASE("Rectangle edges snap to the first guest pixel center at or past them", "[gpu]") {
  const GuestPixelSnapConstants c = GetViewportConstants(0, 0, 1024, 512, 2);
  // With the half pixel offset, an edge 0.25 into a guest pixel covers the next one.
  ModelSnap model = Snap(c, RectangleStrip(c, 256.75f, 128.5f, 768.25f, 384.5f));
  REQUIRE(model.snap);
  CHECK(model.positions[0][0] == (257.0f - 512.0f) / 512.0f);
  CHECK(model.positions[3][0] == (768.0f - 512.0f) / 512.0f);
  // Without the half pixel offset, an edge on a pixel boundary stays.
  const GuestPixelSnapConstants no_offset = GetViewportConstants(0, 0, 1024, 512, 2, false);
  model = Snap(no_offset, RectangleStrip(no_offset, 256.0f, 128.0f, 768.0f, 384.0f));
  REQUIRE(model.snap);
  CHECK(model.positions[0][0] == -0.5f);
  CHECK(model.positions[3][1] == 0.5f);
  // A position off the quantization grid rounds to it first.
  model = Snap(c, RectangleStrip(c, 256.53f, 128.5f, 768.5f, 384.5f));
  REQUIRE(model.snap);
  CHECK(model.positions[0][0] == -0.5f);
}

REX_TEST_CASE("The SPIR-V guest pixel snap computes what the model does", "[gpu]") {
  for (u32 scale = 1; scale <= 3; ++scale) {
    CAPTURE(scale);
    const GuestPixelSnapConstants c = GetViewportConstants(16, 8, 640, 360, scale);
    const GuestPixelSnapConstants placement = GetViewportConstants(16, 8, 640, 360, 2);
    // A rectangle of a non power of two viewport, one with W of 3, and a right triangle.
    const std::vector<std::vector<Float4>> primitives = {
        RectangleStrip(placement, 16.5f, 8.5f, 656.5f, 368.5f),
        RectangleStrip(placement, 100.5f, 50.5f, 200.5f, 60.5f, 3.0f),
        {GuestToClip(placement, 30.5f, 40.5f), GuestToClip(placement, 90.5f, 40.5f),
         GuestToClip(placement, 30.5f, 70.5f)},
        {GuestToClip(placement, 300.5f, 100.5f), GuestToClip(placement, 400.5f, 150.5f),
         GuestToClip(placement, 250.5f, 200.5f), GuestToClip(placement, 350.5f, 250.5f)},
    };
    for (size_t i = 0; i < primitives.size(); ++i) {
      CAPTURE(i);
      std::vector<f32> values = {0.125f, 0.875f, -2.5f, 3.0f};
      values.resize(primitives[i].size());
      CheckSPIRVMatchesModel(c, primitives[i], values);
    }
    CHECK(RunSPIRV(c, primitives[0], {0.0f, 0.0f, 0.0f, 0.0f}).snap == (scale > 1));
  }
}

REX_TEST_CASE("A snapping rectangle list vertex shader rounds the 4 strip vertices to guest pixels",
              "[gpu]") {
  for (bool cull_distances_as_clip : {false, true}) {
    CAPTURE(cull_distances_as_clip);
    auto translate = [&](bool snap) {
      rex::test::SPIRVTranslateOptions options;
      options.type = rex::xenos::ShaderType::kVertex;
      options.edit_modification = [&](rex::gpu::SPIRVShaderTranslator::Modification& modification) {
        modification.vertex.host_vertex_shader_type =
            rex::gpu::Shader::HostVertexShaderType::kRectangleListAsTriangleStrip;
        modification.vertex.interpolator_mask = 0b11;
        modification.vertex.user_clip_plane_count = 2;
        modification.vertex.vertex_kill_and = 1;
        modification.vertex.cull_distances_as_clip = cull_distances_as_clip;
        modification.vertex.guest_pixel_snap = snap;
      };
      return rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 2), options);
    };
    const std::vector<u32> unsnapped = translate(false);
    const std::vector<u32> snapped = translate(true);
    CHECK(CountGLSLStd450(snapped, GLSLstd450RoundEven) ==
          CountGLSLStd450(unsnapped, GLSLstd450RoundEven) + 4);
    CHECK(CountGLSLStd450(snapped, GLSLstd450Ceil) ==
          CountGLSLStd450(unsnapped, GLSLstd450Ceil) + 4);
  }
}

REX_TEST_CASE("Draws with the vertices of one quad are quad sized", "[gpu]") {
  using rex::xenos::PrimitiveType;
  struct Case {
    PrimitiveType type;
    u32 vertex_count;
    bool quad_sized;
  };
  const Case cases[] = {
      {PrimitiveType::kTriangleStrip, 4, true}, {PrimitiveType::kTriangleStrip, 5, false},
      {PrimitiveType::kTriangleFan, 4, true},   {PrimitiveType::kQuadList, 4, true},
      {PrimitiveType::kQuadList, 8, false},     {PrimitiveType::kTriangleList, 6, true},
      {PrimitiveType::kTriangleList, 3, false}, {PrimitiveType::kRectangleList, 3, false},
      {PrimitiveType::kLineStrip, 4, false},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<u32>(c.type), c.vertex_count);
    rex::gpu::PrimitiveProcessor::ProcessingResult result = {};
    result.guest_primitive_type = c.type;
    result.host_vertex_shader_type = rex::gpu::Shader::HostVertexShaderType::kVertex;
    result.guest_draw_vertex_count = c.vertex_count;
    CHECK(result.IsQuadSized() == c.quad_sized);
  }
  // Tessellated quad lists are not.
  rex::gpu::PrimitiveProcessor::ProcessingResult tessellated = {};
  tessellated.guest_primitive_type = PrimitiveType::kQuadList;
  tessellated.host_vertex_shader_type =
      rex::gpu::Shader::HostVertexShaderType::kQuadDomainCPIndexed;
  tessellated.guest_draw_vertex_count = 4;
  CHECK_FALSE(tessellated.IsQuadSized());
}
