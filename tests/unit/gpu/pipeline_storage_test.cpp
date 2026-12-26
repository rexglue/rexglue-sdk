/**
 * @file        tests/unit/gpu/pipeline_storage_test.cpp
 * @brief       Pipeline description storage file helpers.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"

#include <array>
#include <fstream>
#include <span>

#include <rex/platform/file.h>
#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline_storage.h"

namespace {

constexpr std::array<u32, 3> kHeader = {0x53504558, 1, 14};
constexpr rex::gpu::MathAccuracy kExact = rex::gpu::MathAccuracy::kExact;

/** Writes the header and the descriptions to a new storage file. */
void WriteStorage(std::fstream& file, const std::filesystem::path& path,
                  std::span<const u64> descriptions) {
  REQUIRE(rex::platform::OpenStorageFile(file, path));
  rex::platform::AppendStorageFile(file, kHeader.data(), sizeof(kHeader));
  rex::platform::AppendStorageFile(file, descriptions.data(), descriptions.size_bytes());
}

}  // namespace

REX_TEST_CASE("Rewriting pipeline storage keeps the header and the given descriptions in order",
              "[gpu]") {
  rex::test::TempFolder folder;
  const auto path = folder.path / "pipelines.xpso";
  std::fstream file;
  constexpr std::array<u64, 4> kStored = {10, 11, 12, 13};
  WriteStorage(file, path, kStored);
  // Kept at load after skipping the first and the third.
  constexpr std::array<u64, 2> kKept = {11, 13};
  rex::gpu::pipeline_storage::RewriteDescriptions(file, path, sizeof(kHeader),
                                                  std::span<const u64>(kKept));
  constexpr u64 kAppended = 14;
  rex::platform::AppendStorageFile(file, &kAppended, sizeof(kAppended));
  file.flush();
  REQUIRE(rex::platform::GetStorageFileSize(path) == sizeof(kHeader) + 3 * sizeof(u64));
  file.seekg(0);
  std::array<u32, 3> header{};
  REQUIRE(rex::platform::ReadStorageFile(file, header.data(), sizeof(header)) == sizeof(header));
  CHECK(header == kHeader);
  std::array<u64, 3> descriptions{};
  REQUIRE(rex::platform::ReadStorageFile(file, descriptions.data(), sizeof(descriptions)) ==
          sizeof(descriptions));
  CHECK(descriptions == std::array<u64, 3>{11, 13, 14});
}

REX_TEST_CASE("Rewriting pipeline storage with no descriptions leaves only the header", "[gpu]") {
  rex::test::TempFolder folder;
  const auto path = folder.path / "pipelines.xpso";
  std::fstream file;
  constexpr std::array<u64, 2> kStored = {10, 11};
  WriteStorage(file, path, kStored);
  rex::gpu::pipeline_storage::RewriteDescriptions(file, path, sizeof(kHeader),
                                                  std::span<const u64>());
  file.flush();
  CHECK(rex::platform::GetStorageFileSize(path) == sizeof(kHeader));
}

REX_TEST_CASE("A shader modification bump changes the pipeline storage version", "[gpu]") {
  using rex::gpu::pipeline_storage::CombineVersions;
  CHECK(CombineVersions(0x20261208, 15, kExact, kExact, kExact) !=
        CombineVersions(0x20261208, 14, kExact, kExact, kExact));
  constexpr u32 kModification = rex::gpu::SPIRVShaderTranslator::Modification::kVersion;
  CHECK(CombineVersions(0x20261208, kModification + 1, kExact, kExact, kExact) !=
        CombineVersions(0x20261208, kModification, kExact, kExact, kExact));
}

REX_TEST_CASE("A description bump up to the modification date changes the pipeline storage version",
              "[gpu]") {
  using rex::gpu::pipeline_storage::CombineVersions;
  CHECK(CombineVersions(0x20261208, 0x20261208, kExact, kExact, kExact) !=
        CombineVersions(0x20261207, 0x20261208, kExact, kExact, kExact));
}

REX_TEST_CASE("A modification bump up to the description date changes the pipeline storage version",
              "[gpu]") {
  using rex::gpu::pipeline_storage::CombineVersions;
  CHECK(CombineVersions(0x20261207, 0x20261207, kExact, kExact, kExact) !=
        CombineVersions(0x20261207, 0x20261127, kExact, kExact, kExact));
}

REX_TEST_CASE("The math settings have their own pipeline storage versions", "[gpu]") {
  using rex::gpu::pipeline_storage::CombineVersions;
  constexpr rex::gpu::MathAccuracy kFast = rex::gpu::MathAccuracy::kFast;
  CHECK(CombineVersions(0x20261207, 0x20261208, kExact, kExact, kExact) == 0x404C240F);
  CHECK(CombineVersions(0x20261207, 0x20261208, kFast, kExact, kExact) == 0xC04C240F);
  CHECK(CombineVersions(0x20261207, 0x20261208, kExact, kFast, kExact) == 0x484C240F);
  CHECK(CombineVersions(0x20261207, 0x20261208, kExact, kExact, kFast) == 0x504C240F);
  CHECK(CombineVersions(0x20261207, 0x20261208, kFast, kFast, kFast) == 0xD84C240F);
  CHECK(CombineVersions(0x20261214, 20, kExact, kExact, kExact) == 0x20261228);
  CHECK(CombineVersions(0x20261214, 20, kExact, kFast, kExact) == 0x28261228);
}

REX_TEST_CASE("Two dated pipeline storage versions do not wrap", "[gpu]") {
  constexpr u32 kVersion =
      rex::gpu::pipeline_storage::CombineVersions(0x20261207, 0x20261208, kExact, kExact, kExact);
  CHECK(kVersion == 0x404C240F);
  CHECK(kVersion > 0x20261207);
  CHECK(kVersion > 0x20261208);
}
