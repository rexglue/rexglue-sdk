/**
 * @file        base/zstd.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/zstd.h>

#include <format>

#include <zstd.h>

namespace rex::zstd {

namespace {

Result<ZSTD_FrameHeader> ReadDataFrameHeader(std::span<const u8> frame) {
  ZSTD_FrameHeader header{};
  const size_t missing = ZSTD_getFrameHeader(&header, frame.data(), frame.size());
  if (ZSTD_isError(missing) || missing != 0) {
    return Err<ZSTD_FrameHeader>(ErrorCategory::kFormat, "the bytes are not a zstd frame");
  }
  if (header.frameType == ZSTD_skippableFrame) {
    return Err<ZSTD_FrameHeader>(ErrorCategory::kFormat, "the bytes are a skippable frame");
  }
  return header;
}

}  // namespace

Result<u64> GetDecompressedSize(std::span<const u8> frame) {
  const Result<ZSTD_FrameHeader> header = ReadDataFrameHeader(frame);
  if (!header) {
    return Err<u64>(header.error());
  }
  if (header->frameContentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
    return Err<u64>(ErrorCategory::kFormat, "the frame header holds no decoded size");
  }
  return u64{header->frameContentSize};
}

Result<void> Decompress(std::span<const u8> frame, std::span<u8> out) {
  const Result<ZSTD_FrameHeader> header = ReadDataFrameHeader(frame);
  if (!header) {
    return Err(header.error());
  }
  const size_t frame_size = ZSTD_findFrameCompressedSize(frame.data(), frame.size());
  if (ZSTD_isError(frame_size)) {
    return Err(ErrorCategory::kFormat,
               std::format("the frame does not decode ({})", ZSTD_getErrorName(frame_size)));
  }
  if (frame_size != frame.size()) {
    return Err(ErrorCategory::kFormat,
               std::format("the bytes hold {} bytes after the frame", frame.size() - frame_size));
  }
  const size_t written = ZSTD_decompress(out.data(), out.size(), frame.data(), frame.size());
  if (ZSTD_isError(written)) {
    return Err(ErrorCategory::kFormat,
               std::format("the frame does not decode ({})", ZSTD_getErrorName(written)));
  }
  if (written != out.size()) {
    return Err(ErrorCategory::kFormat,
               std::format("the frame decodes to {} bytes, not {}", written, out.size()));
  }
  return {};
}

}  // namespace rex::zstd
