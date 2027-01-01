/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

/*
 * Derived from https://github.com/koolkdev/libertyv/blob/master/libav_wrapper/xma2dec.c
 */

#include <algorithm>
#include <cmath>
#include <cstring>

#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include "kernel/xma/packet.h"
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/memory/stream.h>
#include <rex/platform/sync.h>

#include <simde/x86/ssse3.h>

extern "C" {
#include "libavcodec/avcodec.h"
#include "libavcodec/xmaframes.h"
#include "libavutil/error.h"
}  // extern "C"

namespace rex::kernel {

const u32 XMAContext::kBitsPerPacketHeader;
const u32 XMAContext::kOutputMaxSizeBytes;

namespace {

// One step of the work buffer is 1/32 of a 16 bit sample.
constexpr f32 kOverlapScale = 1 << 20;
constexpr f32 kOverlapLimit = 2147483520.0f;

static_assert(XMAContext::kOverlapValues == AV_XMAFRAMES_OVERLAP_SIZE);

// The value of the decoder overlap that each dword of the work buffer holds.
constexpr std::array<u8, AV_XMAFRAMES_OVERLAP_SIZE> kOverlapOrder = [] {
  std::array<u8, AV_XMAFRAMES_OVERLAP_SIZE> order{};
  for (u32 index = 0; index < order.size(); ++index) {
    u32 reversed = 0;
    for (u32 bit = 0; bit < 6; ++bit) {
      reversed |= (((index >> 1) >> bit) & 1) << (5 - bit);
    }
    if (reversed >= 32) {
      reversed = 63 - reversed;
    }
    order[index] = static_cast<u8>(reversed + 32 * (index & 1));
  }
  return order;
}();

void MergeDecodedFields(const XMA_CONTEXT_DATA& data, const XMA_CONTEXT_DATA& initial_data,
                        bool write_position, XMA_CONTEXT_DATA* fresh) {
  // A loop count the title wrote during the decode wins.
  if (data.loop_count != initial_data.loop_count && fresh->loop_count == initial_data.loop_count) {
    fresh->loop_count = data.loop_count;
  }
  if (data.input_buffer_0_valid != initial_data.input_buffer_0_valid) {
    fresh->input_buffer_0_valid = data.input_buffer_0_valid;
  }
  if (data.input_buffer_1_valid != initial_data.input_buffer_1_valid) {
    fresh->input_buffer_1_valid = data.input_buffer_1_valid;
  }
  if (data.output_buffer_write_offset != initial_data.output_buffer_write_offset) {
    fresh->output_buffer_write_offset = data.output_buffer_write_offset;
  }
  if (data.output_buffer_valid != initial_data.output_buffer_valid) {
    fresh->output_buffer_valid = data.output_buffer_valid;
  }
  // The read offset and the subframe are one position.
  if (write_position) {
    if (data.current_subframe != initial_data.current_subframe) {
      fresh->current_subframe = data.current_subframe;
    }
    if (data.input_buffer_read_offset != initial_data.input_buffer_read_offset) {
      fresh->input_buffer_read_offset = data.input_buffer_read_offset;
    }
  }
  if (data.error_status != initial_data.error_status) {
    fresh->error_status = data.error_status;
  }
  if (data.error_set != initial_data.error_set) {
    fresh->error_set = data.error_set;
  }
  if (data.current_buffer != initial_data.current_buffer) {
    fresh->current_buffer = data.current_buffer;
  }
}

}  // namespace

XMAContext::XMAContext()
    : work_completion_event_(rex::platform::Event::CreateAutoResetEvent(false)) {}

XMAContext::~XMAContext() {
  if (av_packet_) {
    av_packet_free(&av_packet_);
  }
  if (av_context_) {
    avcodec_free_context(&av_context_);
  }
  if (av_frame_) {
    av_frame_free(&av_frame_);
  }
}

int XMAContext::Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr) {
  id_ = id;
  memory_ = memory;
  guest_ptr_ = guest_ptr;

  av_packet_ = av_packet_alloc();
  REX_ASSERT(av_packet_ != nullptr);
  av_packet_->buf = av_buffer_alloc(128 * 1024);

  av_codec_ = avcodec_find_decoder(AV_CODEC_ID_XMAFRAMES);
  if (!av_codec_) {
    REXAPU_FAIL(1, "XMAContext {}: Codec not found", id);
  }

  av_context_ = avcodec_alloc_context3(av_codec_);
  if (!av_context_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate context", id);
  }

  av_context_->channels = 0;
  av_context_->sample_rate = 0;

  av_frame_ = av_frame_alloc();
  if (!av_frame_) {
    REXAPU_FAIL(1, "XMAContext {}: Couldn't allocate frame", id);
  }

  return 0;
}

bool XMAContext::Work() {
  if (!IsAllocated() || !IsEnabled()) {
    return false;
  }

  std::lock_guard<std::mutex> lock(lock_);
  if (!IsAllocated() || !IsEnabled()) {
    return false;
  }
  SetEnabled(false);

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  const XMA_CONTEXT_DATA initial_data = data;

  if (!data.output_buffer_valid) {
    return true;
  }
  if (!data.output_buffer_block_count) {
    REXAPU_ERROR("XMAContext {}: Received 0 for output_buffer_block_count!", GetID());
    return true;
  }

  DecodeStream(&data);
  StoreContextMerged(data, initial_data, context_ptr);
  return true;
}

void XMAContext::Initialize(const XMA_CONTEXT_DATA& data) {
  std::lock_guard<std::mutex> lock(lock_);
  overlap_ = {};
  data.Store(GetAddressSpace()->TranslateVirtual(GetGuestPtr()));
}

void XMAContext::Enable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(true);
}

bool XMAContext::WaitIdle(bool poll) {
  if (poll) {
    return std::unique_lock(lock_, std::try_to_lock).owns_lock();
  }
  std::scoped_lock lock(lock_);
  return true;
}

void XMAContext::Clear() {
  std::lock_guard<std::mutex> lock(lock_);
  REXAPU_DEV("XMAContext: reset context {}", GetID());

  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  XMA_CONTEXT_DATA data(context_ptr);
  ClearLocked(&data);
  data.Store(context_ptr);
}

void XMAContext::ClearLocked(XMA_CONTEXT_DATA* data) {
  data->input_buffer_0_valid = 0;
  data->input_buffer_1_valid = 0;
  data->output_buffer_valid = 0;

  data->input_buffer_read_offset = kBitsPerPacketHeader;
  data->output_buffer_read_offset = 0;
  data->output_buffer_write_offset = 0;

  overlap_ = {};
}

void XMAContext::Disable() {
  std::lock_guard<std::mutex> lock(lock_);
  SetEnabled(false);
}

void XMAContext::Release() {
  std::lock_guard<std::mutex> lock(lock_);
  REX_ASSERT(IsAllocated());

  SetAllocated(false);
  overlap_ = {};
  auto context_ptr = GetAddressSpace()->TranslateVirtual(GetGuestPtr());
  std::memset(context_ptr, 0, sizeof(XMA_CONTEXT_DATA));
}

void XMAContext::SwapInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->current_buffer ^= 1;
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

int XMAContext::GetSampleRate(int id) {
  return kIdToSampleRate[std::min(id, 3)];
}

void XMAContext::EndInputBuffer(XMA_CONTEXT_DATA* data) {
  if (data->GetCurrentInputBufferPacketCount()) {
    SwapInputBuffer(data);
    return;
  }
  // With a packet count of 0 the current buffer stays.
  if (data->current_buffer == 0) {
    data->input_buffer_0_valid = 0;
  } else {
    data->input_buffer_1_valid = 0;
  }
  data->input_buffer_read_offset = kBitsPerPacketHeader;
}

void XMAContext::SkipToNextPacket(XMA_CONTEXT_DATA* data, u32 packet_index) const {
  const u8* buffer = GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress());
  u32 packet_count = data->GetCurrentInputBufferPacketCount();
  if (!packet_count) {
    packet_count = packet_index + 1;
  }

  u32 index = packet_index;
  while (true) {
    const u8 skip_count = xma::GetPacketSkipCount(buffer + size_t{index} * kBytesPerPacket);
    if (skip_count == xma::kNoNextPacket) {
      break;
    }
    index += 1 + skip_count;
    if (index >= packet_count) {
      break;
    }
    const u32 frame_offset = xma::GetPacketFrameOffset(buffer + size_t{index} * kBytesPerPacket);
    if (frame_offset < kBitsPerPacket) {
      data->input_buffer_read_offset = index * kBitsPerPacket + frame_offset;
      return;
    }
  }
  EndInputBuffer(data);
}

u32 XMAContext::FindFrame(XMA_CONTEXT_DATA* data, PacketFrame* frame) {
  while (true) {
    if (!data->IsCurrentInputBufferValid()) {
      return kErrorInputInvalid;
    }
    if (!data->GetCurrentInputBufferAddress()) {
      REXAPU_ERROR("XMAContext {}: Buffer marked valid but has null pointer!", GetID());
      return kErrorInputInvalid;
    }
    const u8* buffer = GetAddressSpace()->TranslatePhysical(data->GetCurrentInputBufferAddress());

    if (data->input_buffer_read_offset < kBitsPerPacketHeader) {
      data->input_buffer_read_offset = kBitsPerPacketHeader;
    }
    const u32 packet_index = data->input_buffer_read_offset / kBitsPerPacket;
    u32 packet_count = data->GetCurrentInputBufferPacketCount();
    if (!packet_count) {
      packet_count = packet_index + 1;
    }
    if (packet_index >= packet_count) {
      REXAPU_ERROR("XMAContext {}: Input read offset {} is at or past the end of the input buffer",
                   GetID(), static_cast<u32>(data->input_buffer_read_offset));
      EndInputBuffer(data);
      continue;
    }

    const u8* packet = buffer + size_t{packet_index} * kBytesPerPacket;
    u32 bit_offset = data->input_buffer_read_offset % kBitsPerPacket;
    const u32 first_frame_offset = xma::GetPacketFrameOffset(packet);
    if (bit_offset < first_frame_offset) {
      if (first_frame_offset >= kBitsPerPacket) {
        SkipToNextPacket(data, packet_index);
        continue;
      }
      bit_offset = first_frame_offset;
      data->input_buffer_read_offset = packet_index * kBitsPerPacket + bit_offset;
    }

    const u8 skip_count = xma::GetPacketSkipCount(packet);
    const u32 next_packet_index = packet_index + 1 + skip_count;
    const u8* next_packet = nullptr;
    if (skip_count != xma::kNoNextPacket && next_packet_index < packet_count) {
      next_packet = buffer + size_t{next_packet_index} * kBytesPerPacket;
    } else {
      const u8 next_buffer = data->current_buffer ^ 1;
      if (data->IsInputBufferValid(next_buffer) && data->GetInputBufferAddress(next_buffer)) {
        next_packet =
            GetAddressSpace()->TranslatePhysical(data->GetInputBufferAddress(next_buffer));
      }
    }

    // A frame size field can go on in the next packet.
    if (!next_packet && kBitsPerPacket - bit_offset < kBitsPerFrameHeader) {
      return kErrorFrameSplit;
    }
    input_buffer_.fill(0);
    std::memcpy(input_buffer_.data(), packet + kBytesPerPacketHeader, kBytesPerPacketData);
    if (next_packet) {
      std::memcpy(input_buffer_.data() + kBytesPerPacketData, next_packet + kBytesPerPacketHeader,
                  kBytesPerPacketData);
    }

    constexpr u32 kDataBits = kBytesPerPacketData * 2 * 8;
    const u32 data_offset = bit_offset - kBitsPerPacketHeader;
    memory::BitStream stream(input_buffer_.data(), kDataBits);
    stream.SetOffset(data_offset);
    const u32 size = static_cast<u32>(stream.Peek(kBitsPerFrameHeader));

    if (size < kBitsPerFrameHeader || size == xma::kMaxFrameLength) {
      SkipToNextPacket(data, packet_index);
      continue;
    }
    if (size > kBitsPerPacket - bit_offset && !next_packet) {
      return kErrorFrameSplit;
    }
    if (data_offset + size > kDataBits) {
      REXAPU_ERROR("XMAContext {}: There are no bits to copy!", GetID());
      SkipToNextPacket(data, packet_index);
      continue;
    }

    *frame = {packet_index, bit_offset, size};
    return 0;
  }
}

void XMAContext::AdvanceFrame(XMA_CONTEXT_DATA* data, const PacketFrame& frame) const {
  // The last bit of a frame is set when another one follows it in the packet.
  if (frame.size < kBitsPerPacket - frame.bit_offset) {
    const u32 last_bit = frame.bit_offset - kBitsPerPacketHeader + frame.size - 1;
    if (input_buffer_[last_bit / 8] & (0x80 >> (last_bit % 8))) {
      data->input_buffer_read_offset =
          frame.packet_index * kBitsPerPacket + frame.bit_offset + frame.size;
      return;
    }
  }
  SkipToNextPacket(data, frame.packet_index);
}

void XMAContext::LoadOverlap(const XMA_CONTEXT_DATA& data) {
  if (!data.work_buffer_ptr) {
    return;
  }
  const auto* work =
      GetAddressSpace()->TranslatePhysical<const rex::LE<i32>*>(data.work_buffer_ptr);
  for (u32 channel = 0; channel < (1u << data.is_stereo); ++channel) {
    for (u32 index = 0; index < kOverlapValues; ++index) {
      overlap_[channel][index] = work[channel * kOverlapValues + index];
    }
  }
}

void XMAContext::SaveOverlap(const XMA_CONTEXT_DATA& data) {
  rex::LE<i32>* work = nullptr;
  if (data.work_buffer_ptr) {
    work = GetAddressSpace()->TranslatePhysical<rex::LE<i32>*>(data.work_buffer_ptr);
  }
  for (u32 channel = 0; channel < (1u << data.is_stereo); ++channel) {
    std::array<f32, kOverlapValues> values;
    if (av_xmaframes_get_overlap(av_context_, static_cast<int>(channel), values.data()) < 0) {
      return;
    }
    for (u32 index = 0; index < kOverlapValues; ++index) {
      overlap_[channel][index] = static_cast<i32>(std::lrintf(
          std::clamp(values[kOverlapOrder[index]] * kOverlapScale, -kOverlapLimit, kOverlapLimit)));
      if (work) {
        work[channel * kOverlapValues + index] = overlap_[channel][index];
      }
    }
  }
}

bool XMAContext::DecodeFrame(const XMA_CONTEXT_DATA& data, const PacketFrame& frame) {
  REX_PROFILE_SCOPE("apu");

  const bool is_two_channel = static_cast<bool>(data.is_stereo);
  if (PrepareDecoder(data.sample_rate, is_two_channel) < 0) {
    return false;
  }
  for (u32 channel = 0; channel < (1u << data.is_stereo); ++channel) {
    std::array<f32, kOverlapValues> values;
    for (u32 index = 0; index < kOverlapValues; ++index) {
      values[kOverlapOrder[index]] = static_cast<f32>(overlap_[channel][index]) / kOverlapScale;
    }
    if (av_xmaframes_set_overlap(av_context_, static_cast<int>(channel), values.data()) < 0) {
      return false;
    }
  }

  memory::BitStream stream(input_buffer_.data(), size_t{kBytesPerPacketData} * 2 * 8);
  stream.SetOffset(frame.bit_offset - kBitsPerPacketHeader);
  xma_frame_.fill(0);
  const u32 padding_start = static_cast<u8>(stream.Copy(xma_frame_.data() + 1, frame.size));

  PreparePacket(frame.size, padding_start);
  if (!DecodePacket(av_context_, av_packet_, av_frame_)) {
    return false;
  }
  ConvertFrame(reinterpret_cast<const u8**>(&av_frame_->data), is_two_channel, frame_.data());
  return true;
}

void XMAContext::DecodeStream(XMA_CONTEXT_DATA* data) {
  const u32 block_count = data->output_buffer_block_count;
  const u32 channels = 1u << data->is_stereo;
  const u32 step = std::max<u32>(1, data->subframe_decode_count);
  u8* output = GetAddressSpace()->TranslatePhysical(data->output_buffer_ptr);
  u32 write_block = data->output_buffer_write_offset % block_count;
  const u32 read_block = data->output_buffer_read_offset % block_count;
  u32 free_blocks = write_block == read_block
                        ? block_count
                        : (read_block + block_count - write_block) % block_count;

  LoadOverlap(*data);

  PacketFrame frame;
  bool frame_held = false;
  bool decoded = false;
  u32 step_left = 0;
  u32 empty_jumps = 0;
  u32 error = 0;
  while (true) {
    if (!free_blocks) {
      data->output_buffer_valid = 0;
      error = kErrorOutputFull;
      break;
    }
    const u32 input_error = frame_held ? 0 : FindFrame(data, &frame);

    const bool is_loop_end_frame = IsAtLoopEnd(*data);
    const u32 end = is_loop_end_frame ? data->loop_subframe_end + 1u : u32{kSubframesPerFrame};
    const u32 start = data->current_subframe;
    const u32 frame_left = start < end ? end - start : 0;

    // A step takes the rest of the frame, then whole frames.
    if (!step_left) {
      const u32 first = std::min(step, frame_left ? frame_left : u32{kSubframesPerFrame});
      const u32 whole = (step - first) / kSubframesPerFrame * kSubframesPerFrame;
      if (free_blocks < (first + whole) * channels) {
        error = kErrorOutputRoom;
        break;
      }
      step_left = step;
    }
    if (input_error) {
      error = input_error;
      break;
    }
    if (!frame_held) {
      decoded = DecodeFrame(*data, frame);
      frame_held = true;
    }

    const u32 count = decoded ? std::min(step_left, frame_left) : 0;
    if (count * channels > free_blocks) {
      error = kErrorOutputRoom;
      break;
    }
    for (u32 block = start * channels; block < (start + count) * channels; ++block) {
      std::memcpy(output + size_t{write_block} * kOutputBytesPerBlock,
                  frame_.data() + size_t{block} * kOutputBytesPerBlock, kOutputBytesPerBlock);
      write_block = (write_block + 1) % block_count;
      --free_blocks;
    }
    step_left -= count;
    if (count) {
      empty_jumps = 0;
    }
    if (decoded && count < frame_left) {
      data->current_subframe = start + count;
      continue;
    }

    // A loop end before the last subframe leaves the overlap of the frame in front of it.
    if (decoded && end == kSubframesPerFrame) {
      SaveOverlap(*data);
    }
    frame_held = false;
    data->current_subframe = 0;
    if (count && step_left < kSubframesPerFrame) {
      step_left = 0;
    }
    if (!is_loop_end_frame) {
      AdvanceFrame(data, frame);
      continue;
    }
    data->input_buffer_read_offset = std::max<u32>(kBitsPerPacketHeader, data->loop_start);
    data->current_subframe = data->loop_subframe_skip;
    if (data->loop_count < 255) {
      data->loop_count--;
    }
    // Two jumps without a block between them would repeat for ever.
    if (++empty_jumps == 2) {
      break;
    }
  }

  data->output_buffer_write_offset = write_block;
  if (error) {
    data->error_status = error;
    data->error_set = 1;
  }
}

void XMAContext::StoreContextMerged(const XMA_CONTEXT_DATA& data,
                                    const XMA_CONTEXT_DATA& initial_data, u8* context_ptr) {
  // False once the title moved the position during the decode.
  bool write_position = true;
  bool wrote_offset = false;
  // Dword 1 precedes dword 0, so a full output ring never reads as empty.
  for (size_t index : {size_t{4}, size_t{2}, size_t{1}, size_t{0}}) {
    ChangeXMAContextDword(context_ptr, index, [&](XMA_CONTEXT_DATA& fresh) {
      if (index == 2 || index == 1) {
        const XMA_CONTEXT_DATA now(context_ptr);
        const u32 subframe = index == 1 ? fresh.current_subframe : now.current_subframe;
        const u32 offset =
            index == 2 ? fresh.input_buffer_read_offset : now.input_buffer_read_offset;
        const u32 left_offset =
            index == 2 ? initial_data.input_buffer_read_offset : data.input_buffer_read_offset;
        write_position =
            write_position && subframe == initial_data.current_subframe && offset == left_offset;
      }
      MergeDecodedFields(data, initial_data, write_position, &fresh);
    });
    if (index == 2) {
      wrote_offset = write_position;
    }
    // The title wrote the subframe after the offset was stored.
    if (index == 1 && wrote_offset && !write_position) {
      ChangeXMAContextDword(context_ptr, 2, [&](XMA_CONTEXT_DATA& fresh) {
        if (fresh.input_buffer_read_offset == data.input_buffer_read_offset) {
          fresh.input_buffer_read_offset = initial_data.input_buffer_read_offset;
        }
      });
    }
  }
}

int XMAContext::PrepareDecoder(int sample_rate, bool is_two_channel) {
  sample_rate = GetSampleRate(sample_rate);

  u32 channels = is_two_channel ? 2 : 1;
  if (av_context_->sample_rate != sample_rate ||
      av_context_->channels != static_cast<int>(channels)) {
    REXAPU_DEV("XMAContext {}: Codec reinit, rate {} to {}, channels {} to {}", GetID(),
               av_context_->sample_rate, sample_rate, av_context_->channels, channels);
    avcodec_free_context(&av_context_);
    av_context_ = avcodec_alloc_context3(av_codec_);

    av_context_->sample_rate = sample_rate;
    av_context_->channels = static_cast<int>(channels);
    av_context_->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;

    if (avcodec_open2(av_context_, av_codec_, nullptr) < 0) {
      REXAPU_FAIL(-1, "XMAContext: Failed to reopen FFmpeg context");
    }
    return 1;
  }
  return 0;
}

void XMAContext::PreparePacket(u32 frame_size, u32 frame_padding) {
  av_packet_->data = xma_frame_.data();
  av_packet_->size = static_cast<int>(1 + ((frame_padding + frame_size) / 8) +
                                      (((frame_padding + frame_size) % 8) ? 1 : 0));

  auto padding_end = av_packet_->size * 8 - (8 + frame_padding + frame_size);
  REX_ASSERT(padding_end < 8);
  xma_frame_[0] = ((frame_padding & 7) << 5) | ((padding_end & 7) << 2);
}

bool XMAContext::DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet,
                              AVFrame* av_frame) const {
  auto ret = avcodec_send_packet(av_context, av_packet);
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error sending packet for decoding, {} ({})", GetID(), errbuf,
                ret);
  }
  ret = avcodec_receive_frame(av_context, av_frame);

  if (ret == AVERROR(EAGAIN)) {
    return false;
  }
  if (ret < 0) {
    char errbuf[AV_ERROR_MAX_STRING_SIZE];
    av_strerror(ret, errbuf, sizeof(errbuf));
    REXAPU_FAIL(false, "XMAContext {}: Error during decoding, {} ({})", GetID(), errbuf, ret);
  }
  return true;
}

void XMAContext::ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer) {
  constexpr int kFractionBits = 5;
  static_assert(kOverlapScale == 1 << (15 + kFractionBits));
  auto out = reinterpret_cast<i16*>(output_buffer);

  static_assert(kSamplesPerFrame % 8 == 0);
  const auto in_channel_0 = reinterpret_cast<const f32*>(samples[0]);
  const simde__m128 scale_mm = simde_mm_set1_ps(kOverlapScale);
  if (is_two_channel) {
    const auto in_channel_1 = reinterpret_cast<const f32*>(samples[1]);
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 6, 7, 12, 13, 4, 5, 10, 11, 2, 3, 8, 9, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 4) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_1[i]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_srai_epi32(simde_mm_cvtps_epi32(in_mm0), kFractionBits);
      simde__m128i out_mm1 = simde_mm_srai_epi32(simde_mm_cvtps_epi32(in_mm1), kFractionBits);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[size_t{i} * 2]), out_mm);
    }
  } else {
    const simde__m128i shufmask =
        simde_mm_set_epi8(14, 15, 12, 13, 10, 11, 8, 9, 6, 7, 4, 5, 2, 3, 0, 1);
    for (u32 i = 0; i < kSamplesPerFrame; i += 8) {
      simde__m128 in_mm0 = simde_mm_loadu_ps(&in_channel_0[i]);
      simde__m128 in_mm1 = simde_mm_loadu_ps(&in_channel_0[i + 4]);
      in_mm0 = simde_mm_mul_ps(in_mm0, scale_mm);
      in_mm1 = simde_mm_mul_ps(in_mm1, scale_mm);
      simde__m128i out_mm0 = simde_mm_srai_epi32(simde_mm_cvtps_epi32(in_mm0), kFractionBits);
      simde__m128i out_mm1 = simde_mm_srai_epi32(simde_mm_cvtps_epi32(in_mm1), kFractionBits);
      simde__m128i out_mm = simde_mm_packs_epi32(out_mm0, out_mm1);
      out_mm = simde_mm_shuffle_epi8(out_mm, shufmask);
      simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(&out[i]), out_mm);
    }
  }
}

}  // namespace rex::kernel
