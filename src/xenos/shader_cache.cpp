/**
 * @file        xenos/shader_cache.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/xenos/shader_cache.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <rex/hash.h>
#include <rex/zstd.h>

#include "xenos/shader/shader_container.h"
#include "xenos/shader_codec.h"

namespace rex::xenos {

namespace {

constexpr const char* kDXILName = "DXIL";
constexpr const char* kSPIRVName = "SPIR-V";
constexpr const char* kMetalName = "Metal";

/** Where an entry places an object of one target and its object without the alpha test. */
struct EntryObjects {
  u32 offset = 0;
  u32 size = 0;
  u32 no_alpha_test_offset = 0;
  u32 no_alpha_test_size = 0;
};

EntryObjects GetDXILObjects(const ShaderCacheEntry& entry) {
  return {entry.dxil_offset, entry.dxil_size, entry.dxil_no_alpha_test_offset,
          entry.dxil_no_alpha_test_size};
}

EntryObjects GetSPIRVObjects(const ShaderCacheEntry& entry) {
  return {entry.spirv_offset, entry.spirv_size, entry.spirv_no_alpha_test_offset,
          entry.spirv_no_alpha_test_size};
}

EntryObjects GetMetalObjects(const ShaderCacheEntry& entry) {
  return {entry.metal_offset, entry.metal_size, entry.metal_no_alpha_test_offset,
          entry.metal_no_alpha_test_size};
}

Error MakeFormatError(const char* target, std::string_view what) {
  return Error(ErrorCategory::kFormat, std::format("the {} shader cache {}", target, what));
}

std::unique_ptr<u32[]> AllocateWords(u64 size) {
  return std::make_unique_for_overwrite<u32[]>(static_cast<size_t>((size + 3) / 4));
}

/**
 * Checks the decoded size of a target against the end of the last object of the entries, then
 * reads the decoded size from the header of the frame.
 *
 * @return The decoded size of the frame, no value when the target was not built, or a kFormat
 *         error.
 */
Result<std::optional<u64>> ReadFrameSize(std::span<const ShaderCacheEntry> entries,
                                         const char* target,
                                         EntryObjects (*get)(const ShaderCacheEntry&),
                                         const CompressedShaderObjects& block) {
  u64 end = 0;
  for (const ShaderCacheEntry& entry : entries) {
    const EntryObjects objects = get(entry);
    end = std::max({end, u64{objects.offset} + objects.size,
                    u64{objects.no_alpha_test_offset} + objects.no_alpha_test_size});
  }
  if (end != block.size) {
    return Err<std::optional<u64>>(MakeFormatError(
        target, std::format("is {} bytes, but its entries end at {}", block.size, end)));
  }
  if (block.bytes.empty()) {
    if (block.size != 0) {
      return Err<std::optional<u64>>(
          MakeFormatError(target, std::format("is empty, not {} bytes", block.size)));
    }
    return std::optional<u64>();
  }
  const Result<u64> size = zstd::GetDecompressedSize(block.bytes);
  if (!size) {
    return Err<std::optional<u64>>(
        MakeFormatError(target, std::format("cannot be decoded ({})", size.error().message)));
  }
  return std::optional<u64>(*size);
}

Result<void> DecompressFrame(const char* target, const CompressedShaderObjects& block, void* out,
                             u64 size) {
  Result<void> decoded = zstd::Decompress(
      block.bytes, std::span<u8>(static_cast<u8*>(out), static_cast<size_t>(size)));
  if (!decoded) {
    return Err(
        MakeFormatError(target, std::format("cannot be decoded ({})", decoded.error().message)));
  }
  return {};
}

u32 ReadLittleEndian32(const u8* bytes) {
  LE<u32> value;
  std::memcpy(&value, bytes, sizeof(value));
  return value;
}

/**
 * Decodes the module at a position of the SPIR-V stream into its place among the objects and moves
 * the position past it.
 *
 * @param shader The shader and, for the second module, its variant, for the error message.
 * @param out The place of the module, empty when the entry has none.
 * @return A kFormat error when the stream does not hold the module of that size.
 */
Result<void> DecodeStreamModule(std::span<const u8> stream, size_t& position,
                                std::string_view shader, std::span<u8> out) {
  if (stream.size() - position < 4) {
    return Err(MakeFormatError(kSPIRVName, std::format("ends before the module of {}", shader)));
  }
  const u32 encoded_size = ReadLittleEndian32(stream.data() + position);
  position += 4;
  if (encoded_size == 0) {
    if (!out.empty()) {
      return Err(MakeFormatError(
          kSPIRVName, std::format("has no module for {}, which has {} bytes", shader, out.size())));
    }
    return {};
  }
  const size_t padded_size = (size_t{encoded_size} + 3) & ~size_t{3};
  if (padded_size > stream.size() - position) {
    return Err(MakeFormatError(
        kSPIRVName,
        std::format("has an encoded size of {} for {}, past the end", encoded_size, shader)));
  }
  const std::span<const u8> module = stream.subspan(position, encoded_size);
  const u64 decoded_size = GetModuleDecodedSize(module);
  if (decoded_size == 0) {
    return Err(MakeFormatError(
        kSPIRVName, std::format("has a smol-v module for {} that does not decode", shader)));
  }
  if (decoded_size != out.size()) {
    return Err(
        MakeFormatError(kSPIRVName, std::format("has a module of {} bytes for {}, which has {}",
                                                decoded_size, shader, out.size())));
  }
  if (!DecodeModule(module, out)) {
    return Err(MakeFormatError(
        kSPIRVName, std::format("has a smol-v module for {} that does not decode", shader)));
  }
  position += padded_size;
  return {};
}

}  // namespace

Result<u64> GetShaderHash(std::span<const u8> file) {
  auto size = ShaderContainer::GetDeclaredSize(file);
  if (!size) {
    return Err<u64>(size.error());
  }
  return HashXXH3(file.first(*size));
}

std::span<const u8> ShaderObjects::Get(const ShaderCacheEntry& entry) const noexcept {
  return Get(entry, true);
}

std::span<const u8> ShaderObjects::Get(const ShaderCacheEntry& entry,
                                       bool alpha_test) const noexcept {
  const EntryObjects objects = target_ == Target::kDXIL    ? GetDXILObjects(entry)
                               : target_ == Target::kSPIRV ? GetSPIRVObjects(entry)
                                                           : GetMetalObjects(entry);
  if (alpha_test || objects.no_alpha_test_size == 0) {
    return GetRange(objects.offset, objects.size);
  }
  return GetRange(objects.no_alpha_test_offset, objects.no_alpha_test_size);
}

std::span<const u8> ShaderObjects::GetRange(u32 offset, u32 size) const noexcept {
  if (u64{offset} + size > size_) {
    return {};
  }
  return {reinterpret_cast<const u8*>(words_.get()) + offset, size};
}

Result<ShaderObjects> ShaderCache::LoadObjects(ShaderObjects::Target target,
                                               const CompressedShaderObjects& block) const {
  const bool dxil = target == ShaderObjects::Target::kDXIL;
  const char* name = dxil ? kDXILName : kMetalName;
  const Result<std::optional<u64>> content_size =
      ReadFrameSize(entries_, name, dxil ? GetDXILObjects : GetMetalObjects, block);
  if (!content_size) {
    return Err<ShaderObjects>(content_size.error());
  }
  if (!*content_size) {
    return ShaderObjects();
  }
  if (**content_size != block.size) {
    return Err<ShaderObjects>(
        MakeFormatError(name, std::format("holds {} bytes, not {}", **content_size, block.size)));
  }
  std::unique_ptr<u32[]> words = AllocateWords(block.size);
  const Result<void> decoded = DecompressFrame(name, block, words.get(), block.size);
  if (!decoded) {
    return Err<ShaderObjects>(decoded.error());
  }
  return ShaderObjects(target, std::move(words), block.size);
}

Result<ShaderObjects> ShaderCache::LoadDXIL() const {
  return LoadObjects(ShaderObjects::Target::kDXIL, dxil_);
}

Result<ShaderObjects> ShaderCache::LoadMetal() const {
  return LoadObjects(ShaderObjects::Target::kMetal, metal_);
}

Result<ShaderObjects> ShaderCache::LoadSPIRV() const {
  const Result<std::optional<u64>> frame_size =
      ReadFrameSize(entries_, kSPIRVName, GetSPIRVObjects, spirv_);
  if (!frame_size) {
    return Err<ShaderObjects>(frame_size.error());
  }
  if (!*frame_size) {
    return ShaderObjects();
  }
  const u64 content_size = **frame_size;
  const u64 limit = u64{entries_.size()} * 64 + u64{spirv_.size} * 2;
  if (content_size > limit) {
    const auto second_modules = std::ranges::count_if(entries_, [](const ShaderCacheEntry& entry) {
      return entry.spirv_no_alpha_test_size != 0;
    });
    return Err<ShaderObjects>(MakeFormatError(
        kSPIRVName,
        std::format("holds {} bytes, more than {} modules of {} bytes encode to", content_size,
                    entries_.size() + static_cast<size_t>(second_modules), spirv_.size)));
  }
  const std::unique_ptr<u32[]> stream_words = AllocateWords(content_size);
  const Result<void> decompressed =
      DecompressFrame(kSPIRVName, spirv_, stream_words.get(), content_size);
  if (!decompressed) {
    return Err<ShaderObjects>(decompressed.error());
  }

  const std::span<const u8> stream(reinterpret_cast<const u8*>(stream_words.get()),
                                   static_cast<size_t>(content_size));
  std::unique_ptr<u32[]> words = AllocateWords(spirv_.size);
  u8* objects = reinterpret_cast<u8*>(words.get());
  size_t position = 0;
  for (const ShaderCacheEntry& entry : entries_) {
    const std::string shader = std::format("shader {:016X}", entry.hash);
    Result<void> module = DecodeStreamModule(
        stream, position, shader, std::span<u8>(objects + entry.spirv_offset, entry.spirv_size));
    if (module) {
      module = DecodeStreamModule(stream, position, shader + " without the alpha test",
                                  std::span<u8>(objects + entry.spirv_no_alpha_test_offset,
                                                entry.spirv_no_alpha_test_size));
    }
    if (!module) {
      return Err<ShaderObjects>(module.error());
    }
  }
  if (position != stream.size()) {
    return Err<ShaderObjects>(MakeFormatError(
        kSPIRVName, std::format("has {} bytes after the last module", stream.size() - position)));
  }
  return ShaderObjects(ShaderObjects::Target::kSPIRV, std::move(words), spirv_.size);
}

}  // namespace rex::xenos
