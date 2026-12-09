/**
 * @file        tests/unit/gpu/dxbc_clip_distances_test.cpp
 * @brief       Clip and cull distance outputs of DXBC vertex shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>

#include "dxbc_translate_helpers.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u8;
using rex::gpu::DXBCShaderTranslator;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct DistanceParameter {
  bool cull;
  u32 semantic_index;
  u32 register_index;
  u8 mask;
  bool operator==(const DistanceParameter&) const = default;
};

/** The SV_ClipDistance and SV_CullDistance parameters of the output signature, in order. */
std::vector<DistanceParameter> OutputDistances(const std::vector<u8>& container) {
  namespace dxbc = rex::gpu::dxbc;
  const auto read = [&container](size_t offset) {
    u32 value = 0;
    if (offset + sizeof(value) <= container.size()) {
      std::memcpy(&value, container.data() + offset, sizeof(value));
    }
    return value;
  };
  std::vector<DistanceParameter> distances;
  const u32 blob_count = read(offsetof(dxbc::ContainerHeader, blob_count));
  for (u32 i = 0; i < blob_count; ++i) {
    const u32 blob_offset = read(sizeof(dxbc::ContainerHeader) + sizeof(u32) * i);
    if (read(blob_offset) != std::to_underlying(dxbc::BlobHeader::FourCC::kOutputSignature)) {
      continue;
    }
    const size_t body = size_t{blob_offset} + sizeof(dxbc::BlobHeader);
    dxbc::Signature signature;
    std::memcpy(&signature, container.data() + body, sizeof(signature));
    for (u32 j = 0; j < signature.parameter_count; ++j) {
      dxbc::SignatureParameter parameter;
      std::memcpy(&parameter,
                  container.data() + body + signature.parameter_info_ptr + sizeof(parameter) * j,
                  sizeof(parameter));
      const std::string name(
          reinterpret_cast<const char*>(container.data() + body + parameter.semantic_name_ptr));
      if (name == "SV_ClipDistance" || name == "SV_CullDistance") {
        distances.push_back({name == "SV_CullDistance", parameter.semantic_index,
                             parameter.register_index, parameter.mask});
      }
    }
  }
  return distances;
}

std::vector<DistanceParameter> TranslateDistances(const XenosOwner& settings,
                                                  const rex::test::DXBCModificationEdit& edit) {
  return OutputDistances(rex::test::TranslateDXBC(
      rex::test::BuildVertexUcode(2, 1), rex::xenos::ShaderType::kVertex, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia, edit));
}

}  // namespace

REX_TEST_CASE("DXBC cull distances take the components after the clip distances",
              "[gpu][shader][dxbc][clip_distances]") {
  XenosOwner settings;
  SECTION("2 clip planes and vertex kill share a register") {
    const auto distances =
        TranslateDistances(settings, [](DXBCShaderTranslator::Modification& modification) {
          modification.vertex.user_clip_plane_count = 2;
          modification.vertex.vertex_kill_and = 1;
        });
    REQUIRE(distances.size() == 2);
    CHECK_FALSE(distances[0].cull);
    CHECK(distances[0].mask == 0b0011);
    CHECK(distances[1].cull);
    CHECK(distances[1].register_index == distances[0].register_index);
    CHECK(distances[1].mask == 0b0100);
  }
  SECTION("6 clip planes and vertex kill") {
    const auto distances =
        TranslateDistances(settings, [](DXBCShaderTranslator::Modification& modification) {
          modification.vertex.user_clip_plane_count = 6;
          modification.vertex.vertex_kill_and = 1;
        });
    REQUIRE(distances.size() == 3);
    CHECK_FALSE(distances[0].cull);
    CHECK(distances[0].mask == 0b1111);
    CHECK_FALSE(distances[1].cull);
    CHECK(distances[1].mask == 0b0011);
    CHECK(distances[2].cull);
    CHECK(distances[2].register_index == distances[1].register_index);
    CHECK(distances[2].mask == 0b0100);
  }
  SECTION("cull planes alone start at the first component") {
    const auto distances =
        TranslateDistances(settings, [](DXBCShaderTranslator::Modification& modification) {
          modification.vertex.user_clip_plane_count = 3;
          modification.vertex.user_clip_plane_cull = 1;
          modification.vertex.vertex_kill_and = 1;
        });
    REQUIRE(distances.size() == 1);
    CHECK(distances[0].cull);
    CHECK(distances[0].mask == 0b1111);
  }
}
