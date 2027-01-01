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

#pragma once

#include <array>
#include <atomic>
#include <bit>
#include <mutex>

#include <rex/kernel/heap.h>
#include <rex/memory.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>

struct AVCodec;
struct AVCodecParserContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;

namespace rex::kernel {

/**
 * Loop points as the title passes them, 12 big endian bytes. XMASetLoopData takes a pointer to
 * one and XMAInitializeContext reads the one embedded in XMA_CONTEXT_INIT.
 */
struct XMA_LOOP_DATA {
  be_u32 loop_start;
  be_u32 loop_end;
  u8 loop_count;
  u8 loop_subframe_end;
  u8 loop_subframe_skip;
};
REX_STATIC_ASSERT_SIZE(XMA_LOOP_DATA, 12);

/**
 * XMA context as laid out in physical memory, 64 bytes of big endian bitfields.
 * Loaded byte swapped so the bitfields apply.
 */
struct XMA_CONTEXT_DATA {
  // DWORD 0
  u32 input_buffer_0_packet_count : 12; /**< XMASetInputBuffer0, 2KB packets, max 4095 */
  u32 loop_count : 8;
  u32 input_buffer_0_valid : 1;
  u32 input_buffer_1_valid : 1;
  u32 output_buffer_block_count : 5; /**< SizeWrite in 256 byte blocks */
  /** XMAGetOutputBufferWriteOffset (OffsetWrite) */
  u32 output_buffer_write_offset : 5;

  // DWORD 1
  u32 input_buffer_1_packet_count : 12; /**< XMASetInputBuffer1, 2KB packets, max 4095 */
  /** XMAPlaybackSetLoop dwLoopSubframeEnd, the last loop frame plays subframes 0..end */
  u32 loop_subframe_end : 2;
  u32 unk_dword_1_a : 3;
  /**
   * XMAPlaybackSetLoop dwLoopSubframeSkip, subframes discarded at loop start.
   * 4 means a whole warm up frame (frame aligned loops).
   */
  u32 loop_subframe_skip : 3;
  u32 subframe_decode_count : 4;
  /** Subframe of the frame at the read offset that the decoder outputs next */
  u32 current_subframe : 3;
  u32 sample_rate : 2; /**< Index into kIdToSampleRate */
  u32 is_stereo : 1;
  u32 unk_dword_1_c : 1;
  u32 output_buffer_valid : 1;

  // DWORD 2
  u32 input_buffer_read_offset : 26; /**< XMAGetInputBufferReadOffset */
  u32 error_status : 5;
  u32 error_set : 1;

  // DWORD 3
  u32 loop_start : 26; /**< XMASetLoopData LoopStartOffset, frame offset in bits */
  u32 parser_error_status : 5;
  u32 parser_error_set : 1;

  // DWORD 4
  u32 loop_end : 26;       /**< XMASetLoopData LoopEndOffset, frame offset in bits */
  u32 packet_metadata : 5; /**< XMAGetPacketMetadata */
  u32 current_buffer : 1;

  // DWORD 5
  u32 input_buffer_0_ptr; /**< Physical address */
  // DWORD 6
  u32 input_buffer_1_ptr; /**< Physical address */
  // DWORD 7
  u32 output_buffer_ptr; /**< Physical address */
  // DWORD 8
  u32 work_buffer_ptr;

  // DWORD 9
  /** XMAGetOutputBufferReadOffset (WriteBufferOffsetRead) */
  u32 output_buffer_read_offset : 5;
  u32 : 25;
  u32 stop_when_done : 1;
  u32 interrupt_when_done : 1;

  u32 unk_dwords_10_15[6];

  explicit XMA_CONTEXT_DATA(const void* ptr) {
    memory::copy_and_swap(reinterpret_cast<u32*>(this), reinterpret_cast<const u32*>(ptr),
                          sizeof(XMA_CONTEXT_DATA) / 4);
  }

  void Store(void* ptr) const {
    memory::copy_and_swap(reinterpret_cast<u32*>(ptr), reinterpret_cast<const u32*>(this),
                          sizeof(XMA_CONTEXT_DATA) / 4);
  }

  /** Takes the five loop fields from the title's loop data, every other field keeps its value. */
  void SetLoopData(const XMA_LOOP_DATA& loop_data) {
    loop_start = loop_data.loop_start;
    loop_end = loop_data.loop_end;
    loop_count = loop_data.loop_count;
    loop_subframe_end = loop_data.loop_subframe_end;
    loop_subframe_skip = loop_data.loop_subframe_skip;
  }

  bool IsInputBufferValid(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_valid : input_buffer_1_valid;
  }

  bool IsCurrentInputBufferValid() const { return IsInputBufferValid(current_buffer); }

  bool IsAnyInputBufferValid() const { return input_buffer_0_valid || input_buffer_1_valid; }

  u32 GetInputBufferAddress(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_ptr : input_buffer_1_ptr;
  }

  u32 GetCurrentInputBufferAddress() const { return GetInputBufferAddress(current_buffer); }

  u32 GetInputBufferPacketCount(u8 buffer_index) const {
    return buffer_index == 0 ? input_buffer_0_packet_count : input_buffer_1_packet_count;
  }

  u32 GetCurrentInputBufferPacketCount() const { return GetInputBufferPacketCount(current_buffer); }
};
REX_STATIC_ASSERT_SIZE(XMA_CONTEXT_DATA, 64);

/**
 * Changes one dword of a context in guest memory with a compare and exchange, so that a write to
 * other bits of it stays.
 *
 * @param context_ptr The context in guest memory.
 * @param index The dword to change.
 * @param change Sets fields of the dword. It runs again when the dword changed meanwhile, and what
 * it does to other dwords is dropped.
 */
template <typename Change>
void ChangeXMAContextDword(void* context_ptr, size_t index, Change&& change) {
  using Words = std::array<u32, sizeof(XMA_CONTEXT_DATA) / sizeof(u32)>;
  be_u32& guest = static_cast<be_u32*>(context_ptr)[index];
  u32 stored = guest.Load(std::memory_order_acquire);
  while (true) {
    Words words{};
    words[index] = stored;
    auto fields = std::bit_cast<XMA_CONTEXT_DATA>(words);
    change(fields);
    const u32 changed = std::bit_cast<Words>(fields)[index];
    if (changed == stored || guest.CompareExchange(stored, changed, std::memory_order_acq_rel)) {
      return;
    }
  }
}

/** A frame of the input buffer. The bit offset is from the start of its packet. */
struct PacketFrame {
  u32 packet_index = 0;
  u32 bit_offset = 0;
  u32 size = 0;
};

static constexpr int kIdToSampleRate[4] = {24000, 32000, 44100, 48000};

/**
 * Decodes the stream of one XMA context.
 * XMA is based on WMA Pro and XMA2 is backward compatible with XMA1.
 */
class XMAContext {
 public:
  static const u32 kBytesPerPacket = 2048;
  static const u32 kBitsPerPacket = kBytesPerPacket * 8;
  static const u32 kBitsPerPacketHeader = 32;
  static const u32 kBitsPerFrameHeader = 15;
  static const u32 kBytesPerPacketHeader = 4;
  static const u32 kBytesPerPacketData = kBytesPerPacket - kBytesPerPacketHeader;

  static const u32 kBytesPerSample = 2;
  static const u32 kSamplesPerFrame = 512;
  static const u32 kSamplesPerSubframe = 128;
  static const u32 kBytesPerFrameChannel = kSamplesPerFrame * kBytesPerSample;
  static const u32 kBytesPerSubframeChannel = kSamplesPerSubframe * kBytesPerSample;

  static const u32 kOutputBytesPerBlock = 256;
  static const u32 kOutputMaxSizeBytes = 31 * kOutputBytesPerBlock;

  static constexpr u32 kSubframesPerFrame = 4;
  static constexpr u32 kOverlapValues = 64;

  static constexpr u32 kErrorOutputFull = 1;
  static constexpr u32 kErrorOutputRoom = 2;
  static constexpr u32 kErrorInputInvalid = 4;
  static constexpr u32 kErrorFrameSplit = 8;

  /**
   * Reports whether the read offset sits on the loop end. A loop end below the packet header means
   * the stream has none.
   *
   * @param data The context data.
   * @return True when the context loops and the read offset equals the loop end.
   */
  static bool IsAtLoopEnd(const XMA_CONTEXT_DATA& data) {
    return data.loop_count > 0 && data.loop_end >= kBitsPerPacketHeader &&
           data.input_buffer_read_offset == data.loop_end;
  }

  explicit XMAContext();
  ~XMAContext();

  int Setup(u32 id, kernel::GuestAddressSpace* memory, u32 guest_ptr);
  bool Work();

  /** Stores a new context and resets what the decoder keeps of the last stream. */
  void Initialize(const XMA_CONTEXT_DATA& data);
  void Enable();
  bool WaitIdle(bool poll);
  void Clear();
  void Disable();
  void Release();

  kernel::GuestAddressSpace* GetAddressSpace() const { return memory_; }

  u32 GetID() const { return id_; }
  u32 GetGuestPtr() const { return guest_ptr_; }
  bool IsAllocated() { return is_allocated_.load(std::memory_order_acquire); }
  bool IsEnabled() { return is_enabled_.load(std::memory_order_acquire); }

  void SetAllocated(bool is_allocated) {
    is_allocated_.store(is_allocated, std::memory_order_release);
  }
  void SetEnabled(bool is_enabled) { is_enabled_.store(is_enabled, std::memory_order_release); }

  void SignalWorkDone() {
    if (work_completion_event_) {
      work_completion_event_->Set();
    }
  }

 private:
  static void SwapInputBuffer(XMA_CONTEXT_DATA* data);
  static void EndInputBuffer(XMA_CONTEXT_DATA* data);
  static int GetSampleRate(int id);

  void SkipToNextPacket(XMA_CONTEXT_DATA* data, u32 packet_index) const;
  u32 FindFrame(XMA_CONTEXT_DATA* data, PacketFrame* frame);
  void AdvanceFrame(XMA_CONTEXT_DATA* data, const PacketFrame& frame) const;

  /** Writes the output blocks of one kick. */
  void DecodeStream(XMA_CONTEXT_DATA* data);
  bool DecodeFrame(const XMA_CONTEXT_DATA& data, const PacketFrame& frame);
  void LoadOverlap(const XMA_CONTEXT_DATA& data);
  void SaveOverlap(const XMA_CONTEXT_DATA& data);
  void ClearLocked(XMA_CONTEXT_DATA* data);

  int PrepareDecoder(int sample_rate, bool is_two_channel);
  void PreparePacket(u32 frame_size, u32 frame_padding);
  bool DecodePacket(AVCodecContext* av_context, const AVPacket* av_packet, AVFrame* av_frame) const;

  void StoreContextMerged(const XMA_CONTEXT_DATA& data, const XMA_CONTEXT_DATA& initial_data,
                          u8* context_ptr);

  /**
   * Converts decoded float samples to byte swapped int16, interleaving two channels.
   * Output saturates because decoder samples can exceed [-1, 1].
   *
   * @param samples The decoded channel sample pointers.
   * @param is_two_channel True when the frame has two channels.
   * @param output_buffer Receives the int16 samples.
   */
  static void ConvertFrame(const u8** samples, bool is_two_channel, u8* output_buffer);

  kernel::GuestAddressSpace* memory_ = nullptr;
  std::unique_ptr<rex::platform::Event> work_completion_event_;

  u32 id_ = 0;
  u32 guest_ptr_ = 0;
  std::mutex lock_;
  std::atomic<bool> is_allocated_ = false;
  std::atomic<bool> is_enabled_ = false;

  AVPacket* av_packet_ = nullptr;
  AVCodec* av_codec_ = nullptr;
  AVCodecContext* av_context_ = nullptr;
  AVFrame* av_frame_ = nullptr;

  /** Data of the packet at the read offset and of the next one, with room for a 64 bit read. */
  std::array<u8, size_t{kBytesPerPacketData} * 2 + 8> input_buffer_;
  /** First byte holds the bit offset */
  std::array<u8, 1 + 4096> xma_frame_;
  /** The decoded frame of the running kick, up to two channels. */
  std::array<u8, size_t{kBytesPerFrameChannel} * 2> frame_;
  /** What the last finished frame leaves for the next one, in the order of the work buffer. */
  std::array<std::array<i32, kOverlapValues>, 2> overlap_{};
};

}  // namespace rex::kernel
