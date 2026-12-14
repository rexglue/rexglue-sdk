/**
 * @file        tests/unit/gpu/texture_register_gradient_aniso_test.cpp
 * @brief       Anisotropic taps of 2D fetches with register gradients in the CPU model.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_register_gradient_aniso.h"

using rex::f32;
using rex::u32;
using rex::gpu::GetRegisterGradientAnisoTaps;
using rex::gpu::RegisterGradientAnisoFetch;
using rex::gpu::RegisterGradientAnisoTaps;
using rex::xenos::AnisoFilter;
using rex::xenos::DataDimension;
using rex::xenos::TextureFetch;

namespace {

constexpr u32 kWidth = 256;
constexpr u32 kHeight = 16;

/** A 256x16 fetch constant with the anisotropy and the mag and min aniso walk bits. */
TextureFetch MakeFetch(AnisoFilter aniso_filter, bool mag_walk, bool min_walk) {
  TextureFetch fetch{};
  fetch.dimension = DataDimension::k2DOrStacked;
  fetch.size_2d.width = kWidth - 1;
  fetch.size_2d.height = kHeight - 1;
  fetch.aniso_filter = aniso_filter;
  fetch.mag_aniso_walk = mag_walk;
  fetch.min_aniso_walk = min_walk;
  return fetch;
}

/** A fetch with the anisotropy of its constant and the gradients in texels. */
RegisterGradientAnisoFetch MakeInstr(std::array<f32, 2> h, std::array<f32, 2> v) {
  RegisterGradientAnisoFetch instr;
  instr.gradient_h = {h[0] / kWidth, h[1] / kHeight};
  instr.gradient_v = {v[0] / kWidth, v[1] / kHeight};
  return instr;
}

/** The tap offsets in texels. */
std::vector<std::array<f32, 2>> TexelOffsets(const RegisterGradientAnisoTaps& taps) {
  std::vector<std::array<f32, 2>> offsets;
  for (u32 i = 0; i < taps.tap_count; ++i) {
    const std::array<f32, 2> offset = taps.TapOffset(i);
    offsets.push_back({offset[0] * kWidth, offset[1] * kHeight});
  }
  return offsets;
}

using Offsets = std::vector<std::array<f32, 2>>;

constexpr std::array<f32, 2> kMinor = {0.0f, 0.25f};

}  // namespace

REX_TEST_CASE("Register gradient taps follow the anisotropy up to the axis ratio",
              "[gpu][texture]") {
  struct Case {
    AnisoFilter aniso_filter;
    u32 tap_count;
    f32 lod;
  };
  const Case cases[] = {
      {AnisoFilter::kDisabled, 1, 4.0f}, {AnisoFilter::kMax11, 1, 4.0f},
      {AnisoFilter::kMax21, 2, 3.0f},    {AnisoFilter::kMax41, 4, 2.0f},
      {AnisoFilter::kMax81, 8, 1.0f},    {AnisoFilter::kMax161, 16, 0.0f},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<u32>(c.aniso_filter));
    const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(
        MakeFetch(c.aniso_filter, true, true), MakeInstr({16, 0}, kMinor));
    CHECK(taps.tap_count == c.tap_count);
    CHECK(taps.lod == c.lod);
  }
  const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(
      MakeFetch(AnisoFilter::kMax41, true, true), MakeInstr({16, 0}, kMinor));
  CHECK(TexelOffsets(taps) == Offsets{{-6, 0}, {-2, 0}, {2, 0}, {6, 0}});
}

REX_TEST_CASE("Register gradient taps take the anisotropy of the instruction over the constant's",
              "[gpu][texture]") {
  RegisterGradientAnisoFetch instr = MakeInstr({16, 0}, kMinor);
  instr.aniso_filter = AnisoFilter::kMax21;
  const RegisterGradientAnisoTaps taps =
      GetRegisterGradientAnisoTaps(MakeFetch(AnisoFilter::kMax161, true, true), instr);
  CHECK(taps.tap_count == 2);
  CHECK(taps.lod == 3.0f);
}

REX_TEST_CASE("Register gradients take one tap at the coordinates without the walk bits",
              "[gpu][texture]") {
  const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(
      MakeFetch(AnisoFilter::kMax41, false, false), MakeInstr({16, 0}, kMinor));
  CHECK(taps.tap_count == 1);
  CHECK(taps.lod == 2.0f);
  CHECK(TexelOffsets(taps) == Offsets{{0, 0}});
}

REX_TEST_CASE("Register gradient taps are at most the major axis rounded up to a power of two",
              "[gpu][texture]") {
  struct Case {
    f32 major;
    f32 lod;
    Offsets offsets;
  };
  const Case cases[] = {
      {1, -2.0f, {{0, 0}}},
      {2, -1.0f, {{-0.5f, 0}, {0.5f, 0}}},
      {4, 0.0f, {{-1.5f, 0}, {-0.5f, 0}, {0.5f, 0}, {1.5f, 0}}},
      {8, 1.0f, {{-3, 0}, {-1, 0}, {1, 0}, {3, 0}}},
      {32, 3.0f, {{-12, 0}, {-4, 0}, {4, 0}, {12, 0}}},
      {64, 4.0f, {{-24, 0}, {-8, 0}, {8, 0}, {24, 0}}},
  };
  for (const Case& c : cases) {
    CAPTURE(c.major);
    const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(
        MakeFetch(AnisoFilter::kMax41, true, true), MakeInstr({c.major, 0}, kMinor));
    CHECK(taps.lod == c.lod);
    CHECK(TexelOffsets(taps) == c.offsets);
  }
}

REX_TEST_CASE("Register gradients walk with the mag walk bit up to LOD 0 and the min one above",
              "[gpu][texture]") {
  struct Case {
    f32 major;
    u32 mag_walk_tap_count;
    u32 min_walk_tap_count;
  };
  // LODs -2, -1, 0 and 2.
  const Case cases[] = {{1, 1, 1}, {2, 2, 1}, {4, 4, 1}, {16, 1, 4}};
  for (const Case& c : cases) {
    CAPTURE(c.major);
    const RegisterGradientAnisoFetch instr = MakeInstr({c.major, 0}, kMinor);
    CHECK(GetRegisterGradientAnisoTaps(MakeFetch(AnisoFilter::kMax41, true, false), instr)
              .tap_count == c.mag_walk_tap_count);
    CHECK(GetRegisterGradientAnisoTaps(MakeFetch(AnisoFilter::kMax41, false, true), instr)
              .tap_count == c.min_walk_tap_count);
  }
}

REX_TEST_CASE("Register gradient taps cover twice the axis difference rounded up to a power of two",
              "[gpu][texture]") {
  struct Case {
    f32 minor;
    f32 lod;
    Offsets offsets;
  };
  const Case cases[] = {
      {16, 4.0f, {{0, 0}}},
      {15, 250.0f / 64.0f, {{-0.5f, 0}, {0.5f, 0}}},
      {14, 243.0f / 64.0f, {{-1, 0}, {1, 0}}},
      {13, 236.0f / 64.0f, {{-2, 0}, {2, 0}}},
      {12, 229.0f / 64.0f, {{-2, 0}, {2, 0}}},
      {11, 221.0f / 64.0f, {{-4, 0}, {4, 0}}},
      {8, 3.0f, {{-4, 0}, {4, 0}}},
      {7, 179.0f / 64.0f, {{-6, 0}, {-2, 0}, {2, 0}, {6, 0}}},
      {4, 2.0f, {{-6, 0}, {-2, 0}, {2, 0}, {6, 0}}},
      {3, 2.0f, {{-6, 0}, {-2, 0}, {2, 0}, {6, 0}}},
  };
  for (const Case& c : cases) {
    CAPTURE(c.minor);
    const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(
        MakeFetch(AnisoFilter::kMax41, true, true), MakeInstr({16, 0}, {0, c.minor}));
    CHECK(taps.lod == c.lod);
    CHECK(TexelOffsets(taps) == c.offsets);
  }
}

REX_TEST_CASE("Register gradient taps walk along the longer gradient", "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch(AnisoFilter::kMax41, true, true);
  const RegisterGradientAnisoTaps vertical =
      GetRegisterGradientAnisoTaps(fetch, MakeInstr(kMinor, {16, 0}));
  CHECK(vertical.lod == 2.0f);
  CHECK(TexelOffsets(vertical) == Offsets{{-6, 0}, {-2, 0}, {2, 0}, {6, 0}});
  const RegisterGradientAnisoTaps diagonal =
      GetRegisterGradientAnisoTaps(fetch, MakeInstr({16, 8}, kMinor));
  // log2(sqrt(16^2 + 8^2)) - 2 in 1/64 steps.
  CHECK(diagonal.lod == 138.0f / 64.0f);
  CHECK(TexelOffsets(diagonal) == Offsets{{-6, -3}, {-2, -1}, {2, 1}, {6, 3}});
}

REX_TEST_CASE("The aniso bias raises the register gradient LOD toward the minor axis",
              "[gpu][texture]") {
  struct Case {
    f32 major;
    int aniso_bias;
    f32 lod;
  };
  // Minor 2 texels.
  const Case cases[] = {{4, 0, 1.0f}, {4, 4, 1.5f}, {4, 7, 1.875f}, {16, 7, 2.0f}};
  for (const Case& c : cases) {
    CAPTURE(c.major, c.aniso_bias);
    TextureFetch fetch = MakeFetch(AnisoFilter::kMax41, true, true);
    fetch.aniso_bias = c.aniso_bias;
    CHECK(GetRegisterGradientAnisoTaps(fetch, MakeInstr({c.major, 0}, {0, 2})).lod == c.lod);
  }
}

REX_TEST_CASE("The LOD biases add to the register gradient LOD after its rounding",
              "[gpu][texture]") {
  TextureFetch fetch = MakeFetch(AnisoFilter::kMax41, true, true);
  // 0.5 in 1/32 steps.
  fetch.lod_bias = 16;
  RegisterGradientAnisoFetch instr = MakeInstr({16, 0}, {0, 12});
  instr.register_lod = 0.25f;
  instr.lod_bias = -0.125f;
  CHECK(GetRegisterGradientAnisoTaps(fetch, instr).lod == 229.0f / 64.0f + 0.625f);
}

REX_TEST_CASE("The LOD biases choose the aniso walk bit of register gradients", "[gpu][texture]") {
  TextureFetch fetch = MakeFetch(AnisoFilter::kMax41, true, false);
  const RegisterGradientAnisoFetch instr = MakeInstr({4, 0}, kMinor);
  CHECK(GetRegisterGradientAnisoTaps(fetch, instr).tap_count == 4);
  fetch.lod_bias = 1;
  CHECK(GetRegisterGradientAnisoTaps(fetch, instr).tap_count == 1);
  fetch.mag_aniso_walk = 0;
  fetch.min_aniso_walk = 1;
  CHECK(GetRegisterGradientAnisoTaps(fetch, instr).tap_count == 4);
}

REX_TEST_CASE("The gradient exponent biases leave register gradient taps alone", "[gpu][texture]") {
  const RegisterGradientAnisoFetch instr = MakeInstr({16, 0}, kMinor);
  for (const std::array<int, 2> adjust : {std::array<int, 2>{-1, 0}, std::array<int, 2>{1, 0},
                                          std::array<int, 2>{0, 5}, std::array<int, 2>{0, -1}}) {
    CAPTURE(adjust[0], adjust[1]);
    TextureFetch fetch = MakeFetch(AnisoFilter::kMax41, true, true);
    fetch.grad_exp_adjust_h = adjust[0];
    fetch.grad_exp_adjust_v = adjust[1];
    const RegisterGradientAnisoTaps taps = GetRegisterGradientAnisoTaps(fetch, instr);
    CHECK(taps.lod == 2.0f);
    CHECK(TexelOffsets(taps) == Offsets{{-6, 0}, {-2, 0}, {2, 0}, {6, 0}});
  }
}
