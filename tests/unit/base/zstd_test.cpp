/**
 * @file        tests/unit/base/zstd_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <vector>

#include <zstd.h>

#include <rex/types.h>
#include <rex/zstd.h>

namespace {

using rex::u32;
using rex::u8;

constexpr u32 kSkippableMagic = 0x184D2A50;

std::vector<u8> MakeContent(size_t size) {
  std::vector<u8> content(size);
  for (size_t i = 0; i < size; ++i) {
    content[i] = static_cast<u8>((i * 7) ^ (i >> 5));
  }
  return content;
}

/** Compresses bytes into one frame whose header holds the decoded size. */
std::vector<u8> MakeFrame(const std::vector<u8>& content) {
  std::vector<u8> frame(ZSTD_compressBound(content.size()));
  const size_t written =
      ZSTD_compress(frame.data(), frame.size(), content.data(), content.size(), 3);
  REQUIRE_FALSE(ZSTD_isError(written));
  frame.resize(written);
  return frame;
}

/** Compresses bytes with the streaming encoder. Its header holds no decoded size. */
std::vector<u8> MakeStreamedFrame(const std::vector<u8>& content) {
  ZSTD_CStream* stream = ZSTD_createCStream();
  REQUIRE(stream != nullptr);
  REQUIRE_FALSE(ZSTD_isError(ZSTD_initCStream(stream, 3)));
  std::vector<u8> frame(ZSTD_compressBound(content.size()) + 64);
  ZSTD_outBuffer out{frame.data(), frame.size(), 0};
  ZSTD_inBuffer in{content.data(), content.size(), 0};
  const size_t compressed = ZSTD_compressStream(stream, &out, &in);
  const size_t left = ZSTD_endStream(stream, &out);
  ZSTD_freeCStream(stream);
  REQUIRE_FALSE(ZSTD_isError(compressed));
  REQUIRE(left == 0);
  REQUIRE(in.pos == in.size);
  frame.resize(out.pos);
  return frame;
}

/**
 * Reads the frame header descriptor. A frame has no decoded size when both its content size field
 * bits and its single segment bit are clear.
 */
bool HasDecodedSize(const std::vector<u8>& frame) {
  REQUIRE(frame.size() > 4);
  return (frame[4] & 0xE0) != 0;
}

void AppendLittleEndian32(std::vector<u8>& bytes, u32 value) {
  const rex::LE<u32> stored(value);
  const auto* begin = reinterpret_cast<const u8*>(&stored);
  bytes.insert(bytes.end(), begin, begin + sizeof(stored));
}

}  // namespace

REX_TEST_CASE("A zstd frame decodes to the bytes it was made from", "[base][zstd]") {
  const std::vector<u8> content = MakeContent(5000);
  const std::vector<u8> frame = MakeFrame(content);
  REQUIRE(HasDecodedSize(frame));
  const rex::Result<rex::u64> size = rex::zstd::GetDecompressedSize(frame);
  REQUIRE(size);
  CHECK(*size == content.size());
  std::vector<u8> decoded(content.size());
  REQUIRE(rex::zstd::Decompress(frame, decoded));
  CHECK(decoded == content);
}

REX_TEST_CASE("A streamed zstd frame has no decoded size and decodes into a buffer of its size",
              "[base][zstd]") {
  const std::vector<u8> content = MakeContent(3000);
  const std::vector<u8> frame = MakeStreamedFrame(content);
  REQUIRE_FALSE(HasDecodedSize(frame));
  const rex::Result<rex::u64> size = rex::zstd::GetDecompressedSize(frame);
  REQUIRE_FALSE(size);
  CHECK(size.error().category == rex::ErrorCategory::kFormat);
  std::vector<u8> decoded(content.size());
  REQUIRE(rex::zstd::Decompress(frame, decoded));
  CHECK(decoded == content);
}

REX_TEST_CASE("A zstd frame does not decode into a buffer of another size", "[base][zstd]") {
  const std::vector<u8> content = MakeContent(1000);
  const std::vector<u8> frame = MakeFrame(content);
  for (const size_t size : {content.size() - 1, content.size() + 1}) {
    INFO(size);
    std::vector<u8> decoded(size);
    const rex::Result<void> result = rex::zstd::Decompress(frame, decoded);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == rex::ErrorCategory::kFormat);
  }
}

REX_TEST_CASE("A skippable zstd frame has no decoded size and does not decode", "[base][zstd]") {
  std::vector<u8> frame;
  AppendLittleEndian32(frame, kSkippableMagic);
  AppendLittleEndian32(frame, 8);
  frame.insert(frame.end(), size_t{8}, u8{0x5A});
  const rex::Result<rex::u64> size = rex::zstd::GetDecompressedSize(frame);
  REQUIRE_FALSE(size);
  CHECK(size.error().category == rex::ErrorCategory::kFormat);
  for (const size_t out_size : {size_t{0}, size_t{8}}) {
    INFO(out_size);
    std::vector<u8> decoded(out_size);
    const rex::Result<void> result = rex::zstd::Decompress(frame, decoded);
    REQUIRE_FALSE(result);
    CHECK(result.error().category == rex::ErrorCategory::kFormat);
  }
}

REX_TEST_CASE("Two zstd frames one after another do not decode as one", "[base][zstd]") {
  const std::vector<u8> first = MakeContent(700);
  const std::vector<u8> second = MakeContent(300);
  std::vector<u8> frames = MakeFrame(first);
  const std::vector<u8> next = MakeFrame(second);
  frames.insert(frames.end(), next.begin(), next.end());
  std::vector<u8> decoded(first.size() + second.size());
  const rex::Result<void> both = rex::zstd::Decompress(frames, decoded);
  REQUIRE_FALSE(both);
  CHECK(both.error().category == rex::ErrorCategory::kFormat);
  decoded.resize(first.size());
  const rex::Result<void> leading = rex::zstd::Decompress(frames, decoded);
  REQUIRE_FALSE(leading);
  CHECK(leading.error().category == rex::ErrorCategory::kFormat);
}
