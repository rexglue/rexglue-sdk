/**
 * @file        tests/unit/gpu/ucode_corpus_test.cpp
 * @brief       The synthetic ucode corpus translates and is deterministic.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <xxhash.h>

#include <rex/types.h>
#include <rex/xenos/state.h>

#include "shader_translate_helpers.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;

constexpr u32 kSPIRVMagic = 0x07230203;

/**
 * Counts the OpImageSample* instructions, opcodes 87 to 94, by the name of the image variable they
 * sample.
 */
std::map<std::string, u32> CountImageSamples(const std::vector<u32>& words) {
  constexpr u32 kOpName = 5;
  constexpr u32 kOpLoad = 61;
  constexpr u32 kOpSampledImage = 86;
  constexpr u32 kOpImageSampleImplicitLod = 87;
  constexpr u32 kOpImageSampleProjDrefExplicitLod = 94;
  std::unordered_map<u32, std::string> names;
  std::unordered_map<u32, u32> loads;
  std::unordered_map<u32, u32> sampled_images;
  std::map<std::string, u32> samples;
  for (size_t i = 5; i < words.size();) {
    const u32 opcode = words[i] & 0xFFFF;
    const u32 count = words[i] >> 16;
    if (!count) {
      break;
    }
    if (opcode == kOpName) {
      std::string name;
      for (size_t j = i + 2; j < i + count; ++j) {
        for (u32 byte = 0; byte < 4; ++byte) {
          const char c = static_cast<char>((words[j] >> (byte * 8)) & 0xFF);
          if (c) {
            name.push_back(c);
          }
        }
      }
      names[words[i + 1]] = std::move(name);
    } else if (opcode == kOpLoad) {
      loads[words[i + 2]] = words[i + 3];
    } else if (opcode == kOpSampledImage) {
      sampled_images[words[i + 2]] = words[i + 3];
    } else if (opcode >= kOpImageSampleImplicitLod && opcode <= kOpImageSampleProjDrefExplicitLod) {
      std::string name = "unknown";
      if (const auto image = sampled_images.find(words[i + 3]); image != sampled_images.end()) {
        if (const auto variable = loads.find(image->second); variable != loads.end()) {
          if (const auto found = names.find(variable->second); found != names.end()) {
            name = found->second;
          }
        }
      }
      ++samples[name];
    }
    i += count;
  }
  return samples;
}

/**
 * The samples of 2D fetches from tf0 to tf<count - 1>, one from the unsigned and one from the
 * signed view of each.
 */
std::map<std::string, u32> ExpectedSamples(u32 count) {
  std::map<std::string, u32> samples;
  for (u32 i = 0; i < count; ++i) {
    samples["xe_texture" + std::to_string(i) + "_2d_u"] = 1;
    samples["xe_texture" + std::to_string(i) + "_2d_s"] = 1;
  }
  return samples;
}

}  // namespace

REX_TEST_CASE("Every corpus shader translates in host render target and FSI modes",
              "[gpu][shader][spirv]") {
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(64, 1);
  REQUIRE(corpus.size() == 64);
  for (const bool fsi : {false, true}) {
    for (size_t i = 0; i < corpus.size(); ++i) {
      INFO("shader " << i << (fsi ? ", FSI" : ", host render target"));
      rex::test::SPIRVTranslateOptions options;
      options.type = corpus[i].type;
      options.fsi = fsi;
      rex::test::PreparedSPIRV prepared(corpus[i].ucode, options);
      REQUIRE(prepared.Translate());
      CHECK(prepared.GetTranslation().GetErrors().empty());
      const std::vector<u32> words = prepared.Words();
      REQUIRE_FALSE(words.empty());
      CHECK(words[0] == kSPIRVMagic);
    }
  }
}

REX_TEST_CASE("A pixel shader with N texture fetches samples N times", "[gpu][shader][spirv]") {
  // Each fetch samples the unsigned and the signed view of its texture, on two branches.
  for (const u32 count : {1u, 4u}) {
    INFO(count << " texture fetches");
    CHECK(CountImageSamples(rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(count, 32))) ==
          ExpectedSamples(count));
  }
}

REX_TEST_CASE("MakeCorpus is deterministic and its shaders are distinct", "[gpu][shader]") {
  const std::vector<rex::test::CorpusShader> corpus = rex::test::MakeCorpus(64, 1);
  const std::vector<rex::test::CorpusShader> again = rex::test::MakeCorpus(64, 1);
  REQUIRE(corpus.size() == again.size());
  std::set<rex::u64> hashes;
  u32 vertex_shaders = 0;
  for (size_t i = 0; i < corpus.size(); ++i) {
    INFO("shader " << i);
    CHECK(corpus[i].type == again[i].type);
    CHECK(corpus[i].ucode == again[i].ucode);
    hashes.insert(XXH3_64bits(corpus[i].ucode.data(), corpus[i].ucode.size() * sizeof(u32)));
    vertex_shaders += corpus[i].type == rex::xenos::ShaderType::kVertex ? 1 : 0;
  }
  CHECK(hashes.size() == 64);
  CHECK(vertex_shaders == 32);
}
