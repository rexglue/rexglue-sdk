/**
 * @file        tests/unit/kernel/xma_decoder_test.cpp
 * @brief       XMA decoder worker lifetime
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "fixture_dir.h"
#include "kernel/xma/context.h"
#include "kernel/xma/decoder.h"
#include <rex/logging/logger.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/exception_handler.h>
#include <rex/ppc/mmio.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/title_runtime.h>

#include "../kernel/kernel_fixture.h"
#include "kernel/title_state.h"

using rex::kernel::X_STATUS;

REX_TEST_CASE("An XMA decoder destroyed without Shutdown stops its worker", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  std::promise<void> destroyed;
  std::future<void> done = destroyed.get_future();
  std::thread([owned = std::move(decoder), signal = std::move(destroyed)]() mutable {
    owned.reset();
    signal.set_value();
  }).detach();
  CHECK(done.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
}

REX_TEST_CASE("An XMA decoder serves the APU block until it is destroyed", "[kernel][xma][mmio]") {
  rex::test::KernelFixture fixture;
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  CHECK(rex::ppc::detail::kMMIOSlots[1].context == decoder.get());
  decoder.reset();
  CHECK(rex::ppc::detail::kMMIOSlots[1].context == nullptr);
}

namespace {

std::unique_ptr<rex::kernel::XMADecoder> MakeDecoder(rex::test::KernelFixture& fixture) {
  auto decoder = std::make_unique<rex::kernel::XMADecoder>(
      StateOf(fixture.GetRuntime()).GetFunctionDispatcher());
  REQUIRE(decoder->Setup() == rex::kernel::X_STATUS_SUCCESS);
  return decoder;
}

}  // namespace

REX_TEST_CASE("Releasing an XMA context twice leaves the released memory alone", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  const rex::u32 context = decoder->AllocateContext();
  REQUIRE(context != 0);
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  decoder->ReleaseContext(context);
  *memory->TranslateVirtual<rex::u8*>(context) = 0x5A;
  decoder->ReleaseContext(context);
  CHECK(*memory->TranslateVirtual<rex::u8*>(context) == 0x5A);
}

REX_TEST_CASE("An XMA context call with a pointer outside the context array does nothing",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  decoder->ReleaseContext(0x1234);
  CHECK(decoder->BlockOnContext(0x1234, true));
  CHECK(decoder->BlockOnContext(0xFFFFFFFF, false));
}

REX_TEST_CASE("Two writes to the same unknown XMA register log one line", "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  rex::Logger* logger = &REX_LOGGER();
  REQUIRE(logger);
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger->AddSink(sink);
  constexpr rex::u32 kUnknown = 0x601 * 4;
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown, 3);
  decoder->WriteRegister(kUnknown + 4, 3);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> out;
  sink.CopySince(0, out);
  std::vector<std::string> unknown;
  for (const auto& message : out) {
    if (message.category == "apu" && message.text.find("unknown register") != std::string::npos) {
      unknown.push_back(message.text);
    }
  }
  REQUIRE(unknown.size() == 2);
  CHECK(unknown[0].find("0601") != std::string::npos);
  CHECK(unknown[1].find("0602") != std::string::npos);
}

REX_TEST_CASE("Signaling an XMA context outside the context array writes no register",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  constexpr rex::u32 kEnableBase = 0x1940;
  const rex::u32 array = decoder->GetContextArrayAddress();
  std::array<rex::u32, 10> before{};
  for (rex::u32 i = 0; i < before.size(); ++i) {
    before[i] = decoder->ReadRegister(kEnableBase + i * 4);
  }
  CHECK_FALSE(decoder->SignalContext(kEnableBase, UINT32_MAX));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array - 64));
  CHECK_FALSE(decoder->SignalContext(kEnableBase, array + 320 * 64));
  for (rex::u32 i = 0; i < before.size(); ++i) {
    CHECK(decoder->ReadRegister(kEnableBase + i * 4) == before[i]);
  }
  CHECK(decoder->SignalContext(0x1A40, array + 5 * 64));
}

REX_TEST_CASE("An XMA loop end inside the packet header is no loop end", "[kernel][xma]") {
  const std::array<rex::u8, sizeof(rex::kernel::XMA_CONTEXT_DATA)> zeros{};
  rex::kernel::XMA_CONTEXT_DATA data(zeros.data());
  data.loop_count = 255;
  data.loop_start = 0;
  data.loop_end = 0;
  data.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  CHECK_FALSE(rex::kernel::XMAContext::IsAtLoopEnd(data));

  data.loop_end = rex::kernel::XMAContext::kBitsPerPacketHeader;
  CHECK(rex::kernel::XMAContext::IsAtLoopEnd(data));

  data.loop_count = 0;
  CHECK_FALSE(rex::kernel::XMAContext::IsAtLoopEnd(data));
}

namespace {

struct LoopRequest {
  rex::u32 loop_start;
  rex::u32 loop_end;
  rex::u8 loop_count;
  rex::u8 loop_subframe_end;
  rex::u8 loop_subframe_skip;
};

// Loop points as a title passes them. Each row keeps its fields apart, and the rows cover a loop
// count of 0 and 255, both ends of each subframe field and a loop end at the 26 bit limit.
constexpr std::array<LoopRequest, 3> kLoopRequests = {{
    {111095, 907281, 255, 0, 1},
    {0x0123456, 0x2ABCDEF, 0, 3, 7},
    {32, 0x3FFFFFF, 1, 2, 0},
}};

using GuestBytes = std::array<rex::u8, sizeof(rex::kernel::XMA_CONTEXT_DATA)>;

rex::u32 LoadBigEndian(const GuestBytes& bytes, std::size_t offset) {
  return (rex::u32{bytes[offset]} << 24) | (rex::u32{bytes[offset + 1]} << 16) |
         (rex::u32{bytes[offset + 2]} << 8) | rex::u32{bytes[offset + 3]};
}

void StoreBigEndian(GuestBytes& bytes, std::size_t offset, rex::u32 value) {
  bytes[offset] = static_cast<rex::u8>(value >> 24);
  bytes[offset + 1] = static_cast<rex::u8>(value >> 16);
  bytes[offset + 2] = static_cast<rex::u8>(value >> 8);
  bytes[offset + 3] = static_cast<rex::u8>(value);
}

// The 12 byte request at the start of a buffer whose other bytes are never zero, so a read that
// strays past the request picks up values no row uses.
GuestBytes RequestBytes(const LoopRequest& request) {
  GuestBytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<rex::u8>(0x80 | (i * 37));
  }
  StoreBigEndian(bytes, 0, request.loop_start);
  StoreBigEndian(bytes, 4, request.loop_end);
  bytes[8] = request.loop_count;
  bytes[9] = request.loop_subframe_end;
  bytes[10] = request.loop_subframe_skip;
  return bytes;
}

// A context whose every field holds a value a store of loop data would not write. The loop subframe
// fields are set to 1 and 5, which no row uses.
GuestBytes ContextBytes() {
  GuestBytes bytes{};
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<rex::u8>(0x11 + i * 53);
  }
  const rex::u32 dword1 = LoadBigEndian(bytes, 4);
  StoreBigEndian(bytes, 4, (dword1 & ~(0x3u << 12) & ~(0x7u << 17)) | (1u << 12) | (5u << 17));
  return bytes;
}

// The context bytes with only the five loop fields replaced, packed by hand from the hardware
// layout: loop_count in bits 12-19 of dword 0, loop_subframe_end in bits 12-13 and
// loop_subframe_skip in bits 17-19 of dword 1, loop_start and loop_end in bits 0-25 of dwords 3
// and 4.
GuestBytes ExpectedContextBytes(const LoopRequest& request) {
  GuestBytes bytes = ContextBytes();
  const rex::u32 dword0 = LoadBigEndian(bytes, 0);
  StoreBigEndian(bytes, 0, (dword0 & ~(0xFFu << 12)) | (rex::u32{request.loop_count} << 12));
  const rex::u32 dword1 = LoadBigEndian(bytes, 4);
  StoreBigEndian(bytes, 4,
                 (dword1 & ~(0x3u << 12) & ~(0x7u << 17)) |
                     (rex::u32{request.loop_subframe_end} << 12) |
                     (rex::u32{request.loop_subframe_skip} << 17));
  const rex::u32 dword3 = LoadBigEndian(bytes, 12);
  StoreBigEndian(bytes, 12, (dword3 & ~0x3FFFFFFu) | request.loop_start);
  const rex::u32 dword4 = LoadBigEndian(bytes, 16);
  StoreBigEndian(bytes, 16, (dword4 & ~0x3FFFFFFu) | request.loop_end);
  return bytes;
}

GuestBytes StoreLoopData(const LoopRequest& request) {
  alignas(16) GuestBytes context = ContextBytes();
  alignas(16) const GuestBytes request_bytes = RequestBytes(request);
  rex::kernel::XMA_CONTEXT_DATA data(context.data());
  data.SetLoopData(*reinterpret_cast<const rex::kernel::XMA_LOOP_DATA*>(request_bytes.data()));
  data.Store(context.data());
  return context;
}

}  // namespace

REX_TEST_CASE("XMA loop data from the title sets the five loop fields of a context",
              "[kernel][xma]") {
  const GuestBytes before_bytes = ContextBytes();
  const rex::kernel::XMA_CONTEXT_DATA before(before_bytes.data());
  for (const LoopRequest& request : kLoopRequests) {
    CAPTURE(request.loop_start, request.loop_end, rex::u32{request.loop_count},
            rex::u32{request.loop_subframe_end}, rex::u32{request.loop_subframe_skip});
    REQUIRE(before.loop_start != request.loop_start);
    REQUIRE(before.loop_end != request.loop_end);
    REQUIRE(before.loop_count != request.loop_count);
    REQUIRE(before.loop_subframe_end != request.loop_subframe_end);
    REQUIRE(before.loop_subframe_skip != request.loop_subframe_skip);

    const GuestBytes context = StoreLoopData(request);
    const rex::kernel::XMA_CONTEXT_DATA after(context.data());
    CHECK(after.loop_start == request.loop_start);
    CHECK(after.loop_end == request.loop_end);
    CHECK(after.loop_count == request.loop_count);
    CHECK(after.loop_subframe_end == request.loop_subframe_end);
    CHECK(after.loop_subframe_skip == request.loop_subframe_skip);
  }
}

REX_TEST_CASE("XMA loop data from the title leaves every other context field alone",
              "[kernel][xma]") {
  for (const LoopRequest& request : kLoopRequests) {
    CAPTURE(request.loop_start, request.loop_end, rex::u32{request.loop_count},
            rex::u32{request.loop_subframe_end}, rex::u32{request.loop_subframe_skip});
    const GuestBytes context = StoreLoopData(request);
    const GuestBytes expected = ExpectedContextBytes(request);
    for (std::size_t i = 0; i < context.size(); ++i) {
      CAPTURE(i);
      CHECK(context[i] == expected[i]);
    }
  }
}

namespace {

rex::u32 AllocPhysicalZero(rex::kernel::GuestAddressSpace* memory, rex::u32 size) {
  auto* heap = memory->LookupHeapByType(true, 4096);
  REQUIRE(heap != nullptr);
  rex::u32 guest_addr = 0;
  REQUIRE(heap->Alloc(
      size, 4096, rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &guest_addr));
  std::memset(memory->TranslateVirtual(guest_addr), 0, size);
  return guest_addr;
}

void WriteBits(rex::u8* buf, rex::u32 bit_offset, rex::u32 value, rex::u32 width) {
  for (rex::u32 i = 0; i < width; ++i) {
    const rex::u32 pos = bit_offset + i;
    const rex::u8 bit = static_cast<rex::u8>((value >> (width - 1 - i)) & 1u);
    if (bit) {
      buf[pos >> 3] |= static_cast<rex::u8>(1u << (7u - (pos & 7u)));
    } else {
      buf[pos >> 3] &= static_cast<rex::u8>(~(1u << (7u - (pos & 7u))));
    }
  }
}

// Smallest frame the mono decoder accepts, zero except its length field and more frames bit.
constexpr rex::u32 kSilentFrameBits = 31;

void WriteSilentFrames(rex::u8* packet, rex::u32 count) {
  for (rex::u32 i = 0; i < count; ++i) {
    const rex::u32 offset = rex::kernel::XMAContext::kBitsPerPacketHeader + i * kSilentFrameBits;
    WriteBits(packet, offset, kSilentFrameBits, rex::kernel::XMAContext::kBitsPerFrameHeader);
    WriteBits(packet, offset + kSilentFrameBits - 1, i + 1 < count ? 1 : 0, 1);
  }
}

}  // namespace

REX_TEST_CASE("XMAContext::Work advances past an XMA1 frame whose 15-bit header spans two packets",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2 * rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  auto* pkt0 = memory->TranslateVirtual<rex::u8*>(in_addr);
  auto* pkt1 = pkt0 + rex::kernel::XMAContext::kBytesPerPacket;

  // XMA1 packets (metadata == 0):
  // Packet 0: first_frame_offset = 32 (header offset field = 0), skip_count = 0.
  // Place two frames in packet 0 so frame_count == 2 and the 3rd frame starts at bit 16376
  // (8 bits remaining < kBitsPerFrameHeader=15, so its 15-bit header spans into packet 1).
  pkt0[0] = 0x08;  // XMA1 seq=0, offset=0
  pkt0[1] = 0x00;
  pkt0[2] = 0x00;  // metadata = 0 (XMA1)
  pkt0[3] = 0x00;  // skip_count = 0

  // Frame 0: offset 32, size 8172 bits -> ends at 8204, trailing more-frames bit = 1.
  WriteBits(pkt0, 32, 8172, 15);
  WriteBits(pkt0, 32 + 8172 - 1, 1, 1);

  // Frame 1: offset 8204, size 8172 bits -> ends at 16376 (8 bits left in packet 0), more = 1.
  WriteBits(pkt0, 8204, 8172, 15);
  WriteBits(pkt0, 8204 + 8172 - 1, 1, 1);

  // Frame 2 (split header): starts at bit 16376 in pkt0, size = 128 bits (8 bits in pkt0, 120 in
  // pkt1). Top 8 bits of 15-bit value 128 (0b0000000_10000000) -> 0b00000001 at pkt0[2047];
  // bottom 7 bits (0b0000000) at pkt1 bits 32..38.
  WriteBits(pkt0, 16376, 128 >> 7, 8);

  // Packet 1: first_frame_offset = 32 + 120 = 152 (offset field = 120), metadata = 0 (XMA1).
  const rex::u32 pkt1_off = 120;
  pkt1[0] = static_cast<rex::u8>(0x18 | ((pkt1_off >> 13) & 0x03));
  pkt1[1] = static_cast<rex::u8>((pkt1_off >> 5) & 0xFF);
  pkt1[2] = static_cast<rex::u8>((pkt1_off & 0x1F) << 3);  // metadata = 0 (XMA1)
  pkt1[3] = 0x00;
  WriteBits(pkt1, 32, 128 & 0x7F, 7);
  // End-of-stream marker at packet 1's first_frame_offset (152): 0x7FFF.
  WriteBits(pkt1, 32 + pkt1_off, 0x7FFF, 15);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 2;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = 16376;  // right on the split-header frame in packet 0
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;  // 48 kHz
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  // Must have advanced out of packet 0 into packet 1 and consumed buffer 0 (hitting packet 1's
  // 0x7FFF end marker and swapping input buffers) rather than wrapping back into packet 0.
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.current_buffer == 1);
  CHECK(after.error_status == rex::kernel::XMAContext::kErrorInputInvalid);
}

REX_TEST_CASE("XMAContext::Work visits a trailing XMA1 split-header frame after the prior frame",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2 * rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  auto* pkt0 = memory->TranslateVirtual<rex::u8*>(in_addr);

  pkt0[0] = 0x08;  // XMA1 seq=0, offset=0
  pkt0[1] = 0x00;
  pkt0[2] = 0x00;  // metadata = 0 (XMA1)
  pkt0[3] = 0x00;

  // Frame 0: offset 32, size 8172 -> ends at 8204, more = 1.
  WriteBits(pkt0, 32, 8172, 15);
  WriteBits(pkt0, 32 + 8172 - 1, 1, 1);

  // Frame 1: offset 8204, size 8172 -> ends at 16376 (8 bits remaining), more = 1.
  WriteBits(pkt0, 8204, 8172, 15);
  WriteBits(pkt0, 8204 + 8172 - 1, 1, 1);

  // Frame 2 (split header at bit 16376): 8 bits of its size are in pkt0, and the packet with the
  // other 7 is not there.
  WriteBits(pkt0, 16376, 0xFF, 8);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  auto run_from_frame1 = [&]() {
    rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
    init.input_buffer_0_ptr = in_phys;
    init.input_buffer_0_packet_count = 1;
    init.input_buffer_0_valid = 1;
    init.input_buffer_read_offset = 8204;  // Frame 1 (immediately preceding the split-header frame)
    init.output_buffer_ptr = out_phys;
    init.output_buffer_block_count = 8;
    init.output_buffer_read_offset = 0;
    init.output_buffer_write_offset = 0;
    init.output_buffer_valid = 1;
    init.subframe_decode_count = 1;
    init.sample_rate = 3;
    init.is_stereo = 0;
    init.current_buffer = 0;
    init.error_status = 0;
    init.Store(memory->TranslateVirtual(ctx_addr));

    ctx->Enable();
    REQUIRE(ctx->Work());
    return rex::kernel::XMA_CONTEXT_DATA(memory->TranslateVirtual(ctx_addr));
  };

  // With Frame 1's more-frames bit = 1, the decoder must advance to Frame 2 at bit 16376.
  const rex::kernel::XMA_CONTEXT_DATA visited = run_from_frame1();
  CHECK(visited.input_buffer_read_offset == 16376);
  CHECK(visited.error_status == rex::kernel::XMAContext::kErrorFrameSplit);

  // With Frame 1's more-frames bit = 0, trailing bits are padding, not a split-header frame.
  WriteBits(pkt0, 8204 + 8172 - 1, 0, 1);
  const rex::kernel::XMA_CONTEXT_DATA skipped_padding = run_from_frame1();
  CHECK(skipped_padding.input_buffer_0_valid == 0);
  CHECK(skipped_padding.current_buffer == 1);
  CHECK(skipped_padding.error_status == rex::kernel::XMAContext::kErrorInputInvalid);
}

REX_TEST_CASE("XMAInitializeContext preserves non-zero input_buffer_read_offset", "[kernel]") {
  rex::test::KernelFixture fixture;
  auto& state = StateOf(fixture.GetRuntime());
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}));
  auto* memory = state.GetAddressSpace();
  constexpr rex::u32 kStream2Offset = (2u << 14) + 32u;

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 ctx_out = c.Alloc(4);
    REQUIRE(c.Kernel("XMACreateContext", {ctx_out}) == rex::kernel::X_STATUS_SUCCESS);
    const rex::u32 ctx_addr = c.Load32(ctx_out);
    REQUIRE(ctx_addr != 0);

    const rex::u32 in_buf = AllocPhysicalZero(memory, 2048 * 4);
    const rex::u32 out_buf = AllocPhysicalZero(memory, 2048);

    // XMA_CONTEXT_INIT: 56 bytes big-endian (see xboxkrnl_audio_xma.cpp).
    const rex::u32 init_addr = c.Alloc(56);
    c.Store32(init_addr + 0, in_buf);           // input_buffer_0_ptr
    c.Store32(init_addr + 4, 4);                // input_buffer_0_packet_count
    c.Store32(init_addr + 8, 0);                // input_buffer_1_ptr
    c.Store32(init_addr + 12, 0);               // input_buffer_1_packet_count
    c.Store32(init_addr + 16, kStream2Offset);  // input_buffer_read_offset
    c.Store32(init_addr + 20, out_buf);         // output_buffer_ptr
    c.Store32(init_addr + 24, 8);               // output_buffer_block_count
    c.Store32(init_addr + 28, 0);               // work_buffer_ptr
    c.Store32(init_addr + 32, 1);               // subframe_decode_count
    c.Store32(init_addr + 36, 1);               // channel_count
    c.Store32(init_addr + 40, 3);               // sample_rate (48 kHz)

    REQUIRE(c.Kernel("XMAInitializeContext", {ctx_addr, init_addr}) == 0);

    const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
    CHECK(after.input_buffer_read_offset == kStream2Offset);
    CHECK(after.output_buffer_block_count == 8);

    c.Kernel("XMAReleaseContext", {ctx_addr});
  });
}

REX_TEST_CASE("XMAContext::Work goes on inside a frame only while its input buffer is valid",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 3;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA pending(memory->TranslateVirtual(ctx_addr));
  REQUIRE(pending.output_buffer_write_offset == 0);
  REQUIRE(pending.output_buffer_valid == 0);
  REQUIRE(pending.current_subframe == 3);
  REQUIRE(pending.input_buffer_0_valid == 1);

  pending.output_buffer_valid = 1;
  pending.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  rex::kernel::XMA_CONTEXT_DATA resumed(memory->TranslateVirtual(ctx_addr));
  REQUIRE(resumed.input_buffer_read_offset ==
          rex::kernel::XMAContext::kBitsPerPacketHeader + kSilentFrameBits);
  REQUIRE(resumed.current_subframe == 2);

  resumed.input_buffer_0_valid = 0;
  resumed.output_buffer_valid = 1;
  resumed.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 1);
  CHECK(after.current_subframe == 2);
  CHECK(after.error_status == rex::kernel::XMAContext::kErrorInputInvalid);
}

REX_TEST_CASE("XMAContext::Work keeps output_buffer_valid set when zero blocks are written",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  // A packet with skip_count 0xFF holds no decodable frame.
  auto* pkt = memory->TranslateVirtual<rex::u8*>(in_addr);
  pkt[3] = 0xFF;

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 8;
  init.output_buffer_read_offset = 0;
  init.output_buffer_write_offset = 0;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 1);
}

REX_TEST_CASE("XMAContext::Work clears output_buffer_valid when writes fill and wrap the ring",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 1024);
  const rex::u32 in_phys = memory->GetPhysicalAddress(in_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in_addr), 3);

  auto ctx = std::make_unique<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacketHeader;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 4;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  REQUIRE(ctx->Work());

  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_read_offset ==
        rex::kernel::XMAContext::kBitsPerPacketHeader + kSilentFrameBits);
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 0);
}

namespace {

rex::u32 WorkWithReadOffsetAtBufferEnd(rex::kernel::GuestAddressSpace* memory,
                                       bool second_buffer_valid) {
  const rex::u32 ctx_addr = AllocPhysicalZero(memory, 64);
  const rex::u32 in0_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 in1_addr = AllocPhysicalZero(memory, rex::kernel::XMAContext::kBytesPerPacket);
  const rex::u32 out_addr = AllocPhysicalZero(memory, 2048);
  const rex::u32 in0_phys = memory->GetPhysicalAddress(in0_addr);
  const rex::u32 in1_phys = memory->GetPhysicalAddress(in1_addr);
  const rex::u32 out_phys = memory->GetPhysicalAddress(out_addr);
  REQUIRE(in0_phys != UINT32_MAX);
  REQUIRE(in1_phys != UINT32_MAX);
  REQUIRE(out_phys != UINT32_MAX);

  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(in1_addr), 3);

  auto ctx = std::make_shared<rex::kernel::XMAContext>();
  REQUIRE(ctx->Setup(0, memory, ctx_addr) == 0);
  ctx->SetAllocated(true);

  rex::kernel::XMA_CONTEXT_DATA init(memory->TranslateVirtual(ctx_addr));
  init.input_buffer_0_ptr = in0_phys;
  init.input_buffer_0_packet_count = 1;
  init.input_buffer_0_valid = 1;
  init.input_buffer_1_ptr = in1_phys;
  init.input_buffer_1_packet_count = 1;
  init.input_buffer_1_valid = second_buffer_valid ? 1 : 0;
  init.input_buffer_read_offset = rex::kernel::XMAContext::kBitsPerPacket;
  init.output_buffer_ptr = out_phys;
  init.output_buffer_block_count = 3;
  init.output_buffer_valid = 1;
  init.subframe_decode_count = 1;
  init.sample_rate = 3;
  init.is_stereo = 0;
  init.Store(memory->TranslateVirtual(ctx_addr));

  ctx->Enable();
  auto finished = std::make_shared<std::promise<void>>();
  std::future<void> done = finished->get_future();
  std::thread([ctx, finished] {
    ctx->Work();
    finished->set_value();
  }).detach();

  if (done.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
    return 0;
  }
  return ctx_addr;
}

}  // namespace

REX_TEST_CASE("XMAContext::Work ends an input buffer whose read offset is at its end", "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, false);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 0);
  CHECK(after.current_buffer == 1);
  CHECK(after.input_buffer_read_offset == rex::kernel::XMAContext::kBitsPerPacketHeader);
  CHECK(after.output_buffer_write_offset == 0);
}

REX_TEST_CASE("XMAContext::Work continues in the second input buffer after the first one ends",
              "[kernel]") {
  rex::test::KernelFixture fixture;
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 ctx_addr = WorkWithReadOffsetAtBufferEnd(memory, true);
  REQUIRE(ctx_addr != 0);
  const rex::kernel::XMA_CONTEXT_DATA after(memory->TranslateVirtual(ctx_addr));
  CHECK(after.input_buffer_0_valid == 0);
  CHECK(after.input_buffer_1_valid == 1);
  CHECK(after.current_buffer == 1);
  CHECK(after.output_buffer_write_offset == 0);
  CHECK(after.output_buffer_valid == 0);
  CHECK(after.current_subframe == 3);
}

REX_TEST_CASE("XMABlockWhileInUse returns for a context that is disabled, reset or released",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto& state = StateOf(fixture.GetRuntime());
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}));
  auto* memory = state.GetAddressSpace();

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 ctx_out = c.Alloc(4);
    REQUIRE(c.Kernel("XMACreateContext", {ctx_out}) == rex::kernel::X_STATUS_SUCCESS);
    const rex::u32 context = c.Load32(ctx_out);
    const rex::u32 init = c.Alloc(56);
    c.Store32(init + 0, AllocPhysicalZero(memory, 2048 * 4));
    c.Store32(init + 4, 4);
    c.Store32(init + 20, AllocPhysicalZero(memory, 2048));
    c.Store32(init + 24, 8);
    c.Store32(init + 32, 1);
    c.Store32(init + 36, 1);
    c.Store32(init + 40, 3);
    REQUIRE(c.Kernel("XMAInitializeContext", {context, init}) == 0);

    c.Kernel("XMADisableContext", {context, 1});
    c.Kernel("XMASetInputBuffer0Valid", {context});
    c.Store32(context + offsetof(rex::kernel::XMA_CONTEXT_DATA, work_buffer_ptr), 1);
    c.Kernel("XMABlockWhileInUse", {context});
    c.Kernel("XMAEnableContext", {context});
    c.Kernel("XMABlockWhileInUse", {context});
    REQUIRE(c.Kernel("XMAInitializeContext", {context, init}) == 0);
    c.Kernel("XMABlockWhileInUse", {context});
    c.Kernel("XMAReleaseContext", {context});
    c.Kernel("XMABlockWhileInUse", {context});
    SUCCEED();
  });
}

namespace {

struct DecodeHold {
  rex::u8* page = nullptr;
  std::shared_future<void> released;
  std::promise<void> reached;
};

bool HoldDecode(rex::platform::Exception* ex, void* data) {
  auto* hold = static_cast<DecodeHold*>(data);
  const auto fault = static_cast<uintptr_t>(ex->GetFaultAddress());
  const auto page = reinterpret_cast<uintptr_t>(hold->page);
  if (fault < page || fault >= page + rex::kernel::kPageSize64KiB) {
    return false;
  }
  hold->reached.set_value();
  hold->released.wait_for(std::chrono::seconds(10));
  return rex::memory::Protect(hold->page, rex::kernel::kPageSize64KiB,
                              rex::memory::PageAccess::kReadWrite, nullptr);
}

}  // namespace

REX_TEST_CASE("XMADisableContext without wait returns E_FALSE while the context decodes",
              "[kernel][xma]") {
  rex::test::KernelFixture fixture;
  auto& state = StateOf(fixture.GetRuntime());
  REQUIRE(state.AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}));
  auto* memory = state.GetAddressSpace();
  rex::u32 input = 0;
  REQUIRE(memory->LookupHeapByType(true, rex::kernel::kPageSize64KiB)
              ->Alloc(rex::kernel::kPageSize64KiB, rex::kernel::kPageSize64KiB,
                      rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit,
                      rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false,
                      &input));
  WriteSilentFrames(memory->TranslateVirtual<rex::u8*>(input), 3);
  std::promise<void> release;
  DecodeHold hold{memory->TranslatePhysical(memory->GetPhysicalAddress(input)),
                  release.get_future().share(),
                  {}};
  std::future<void> reached = hold.reached.get_future();

  fixture.RunOnGuestThread([&](rex::test::Caller& c) {
    const rex::u32 ctx_out = c.Alloc(4);
    REQUIRE(c.Kernel("XMACreateContext", {ctx_out}) == rex::kernel::X_STATUS_SUCCESS);
    const rex::u32 context = c.Load32(ctx_out);
    const rex::u32 init = c.Alloc(56);
    for (rex::u32 offset = 0; offset < 56; offset += 4) {
      c.Store32(init + offset, 0);
    }
    c.Store32(init + 0, input);
    c.Store32(init + 4, 1);
    c.Store32(init + 16, rex::kernel::XMAContext::kBitsPerPacketHeader);
    c.Store32(init + 20, AllocPhysicalZero(memory, 2048));
    c.Store32(init + 24, 8);
    c.Store32(init + 32, 1);
    c.Store32(init + 36, 1);
    c.Store32(init + 40, 3);
    REQUIRE(c.Kernel("XMAInitializeContext", {context, init}) == 0);
    c.Kernel("XMASetInputBuffer0Valid", {context});
    c.Kernel("XMASetOutputBufferValid", {context});

    REQUIRE(rex::memory::Protect(hold.page, rex::kernel::kPageSize64KiB,
                                 rex::memory::PageAccess::kNoAccess, nullptr));
    rex::platform::ExceptionHandler::Install(HoldDecode, &hold);
    const rex::u32 decoding =
        c.Spawn([context](rex::test::Caller& d) { d.Kernel("XMAEnableContext", {context}); });
    CHECK(reached.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    CHECK(c.Kernel("XMADisableContext", {context, 0}) ==
          static_cast<rex::u32>(rex::kernel::X_E_FALSE));
    release.set_value();
    rex::test::Join(c, decoding);
    rex::platform::ExceptionHandler::Uninstall(HoldDecode, &hold);
    CHECK(c.Kernel("XMADisableContext", {context, 0}) == 0);
    c.Kernel("XMAReleaseContext", {context});
  });
}

namespace {

constexpr rex::u32 kEnableContextRegister = 0x1940;
constexpr rex::u32 kDisableContextRegister = 0x1A40;
constexpr rex::u32 kClearContextRegister = 0x1A80;

constexpr std::size_t kWorkBufferBytes = 512;
constexpr rex::u32 kNoInputBuffer = 0xFFFFFFFF;
constexpr std::array<rex::u8, 4> kOutputFill = {0xDE, 0xAD, 0xBE, 0xEF};
constexpr int kMaxSampleDifference = 1;

// A capture runs up to 2 contexts. Each has its own part of the output and of the work buffer.
constexpr std::size_t kContextCount = 2;
constexpr std::size_t kContextOutputBytes = 8192;

// Half a step of a 16 bit sample.
constexpr rex::i64 kMaxOverlapDifference = 16;
constexpr std::size_t kOverlapBytesPerChannel = 256;

// A kick with this flag goes without the write to the clear register.
constexpr rex::u32 kKickWithoutClear = 1;

enum class XMAEventType : rex::u8 { kInitialize = 1, kKick = 2, kClear = 3, kRelease = 4 };

struct XMAEvent {
  XMAEventType type;
  rex::u32 context;
  rex::u32 flags;
  std::span<const rex::u8> before;
  std::span<const rex::u8> after;
  std::span<const rex::u8> work_before;
  std::span<const rex::u8> work_after;
  std::span<const rex::u8> blocks;
};

struct XMACapture {
  std::span<const rex::u8> input;
  std::vector<XMAEvent> events;
};

struct XMABufferAddresses {
  rex::u32 input;
  rex::u32 output;
  rex::u32 work;
};

std::vector<rex::u8> ReadXMAFixture(std::string_view name) {
  std::ifstream file(rex::test::GetXMAFixtureFolder() / name, std::ios::binary);
  REQUIRE(file.is_open());
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

XMACapture ReadXMACapture(std::span<const rex::u8> file) {
  std::span<const rex::u8> rest = file;
  const auto take = [&rest](std::size_t size) {
    REQUIRE(size <= rest.size());
    const std::span<const rex::u8> taken = rest.first(size);
    rest = rest.subspan(size);
    return taken;
  };
  const auto take_word = [&take] { return rex::memory::load_and_swap<rex::u32>(take(4).data()); };

  REQUIRE(take_word() == 0x584D4154);
  REQUIRE(take_word() == 1);
  const rex::u32 input_size = take_word();
  const rex::u32 event_count = take_word();
  take(16);

  XMACapture capture{take(input_size), {}};
  for (rex::u32 i = 0; i < event_count; ++i) {
    const auto type = static_cast<XMAEventType>(take_word());
    const rex::u32 context = take_word();
    REQUIRE(context < kContextCount);
    const rex::u32 flags = take_word();
    const rex::u32 block_count = take_word();
    take(16);
    capture.events.push_back({
        .type = type,
        .context = context,
        .flags = flags,
        .before = take(sizeof(rex::kernel::XMA_CONTEXT_DATA)),
        .after = take(sizeof(rex::kernel::XMA_CONTEXT_DATA)),
        .work_before = take(kWorkBufferBytes),
        .work_after = take(kWorkBufferBytes),
        .blocks = take(std::size_t{block_count} * rex::kernel::XMAContext::kOutputBytesPerBlock),
    });
  }
  REQUIRE(rest.empty());
  return capture;
}

GuestBytes ContextWithAddresses(std::span<const rex::u8> file_context,
                                const XMABufferAddresses& addresses) {
  rex::kernel::XMA_CONTEXT_DATA data(file_context.data());
  const auto input_address = [&addresses](rex::u32 offset) {
    return offset == kNoInputBuffer ? 0 : addresses.input + offset;
  };
  data.input_buffer_0_ptr = input_address(data.input_buffer_0_ptr);
  data.input_buffer_1_ptr = input_address(data.input_buffer_1_ptr);
  data.output_buffer_ptr += addresses.output;
  data.work_buffer_ptr += addresses.work;
  GuestBytes bytes{};
  data.Store(bytes.data());
  return bytes;
}

void ApplyTitleChanges(rex::u8* guest, std::span<const rex::u8> last_after,
                       std::span<const rex::u8> before) {
  for (std::size_t i = 0; i < before.size(); ++i) {
    const rex::u8 changed = last_after[i] ^ before[i];
    guest[i] = static_cast<rex::u8>((guest[i] & ~changed) | (before[i] & changed));
  }
}

// The title writes whole dwords to the work buffer.
void ApplyTitleWork(rex::u8* guest, std::span<const rex::u8> last_after,
                    std::span<const rex::u8> before) {
  for (std::size_t i = 0; i < before.size(); i += 4) {
    if (std::memcmp(last_after.data() + i, before.data() + i, 4) != 0) {
      std::memcpy(guest + i, before.data() + i, 4);
    }
  }
}

void CheckWork(const rex::u8* guest_work, std::span<const rex::u8> console_work,
               rex::u32 channels) {
  for (std::size_t i = 0; i < channels * kOverlapBytesPerChannel; i += 4) {
    const rex::i64 sdk = rex::memory::load<rex::LE<rex::i32>>(guest_work + i).Get();
    const rex::i64 console = rex::memory::load<rex::LE<rex::i32>>(console_work.data() + i).Get();
    if (std::abs(sdk - console) > kMaxOverlapDifference) {
      CAPTURE(i, sdk, console);
      FAIL_CHECK("The first work buffer dword that differs from the console");
      break;
    }
  }
}

void FillOutput(std::span<rex::u8> output) {
  for (std::size_t i = 0; i < output.size(); ++i) {
    output[i] = kOutputFill[i % kOutputFill.size()];
  }
}

bool HoldsFill(std::span<const rex::u8> output, std::size_t offset) {
  return output[offset] == kOutputFill[offset % kOutputFill.size()];
}

void CheckContext(const rex::u8* guest_context, std::span<const rex::u8> console_context) {
  const rex::kernel::XMA_CONTEXT_DATA sdk(guest_context);
  const rex::kernel::XMA_CONTEXT_DATA console(console_context.data());
  CHECK(rex::u32{sdk.input_buffer_0_valid} == rex::u32{console.input_buffer_0_valid});
  CHECK(rex::u32{sdk.input_buffer_1_valid} == rex::u32{console.input_buffer_1_valid});
  CHECK(rex::u32{sdk.current_buffer} == rex::u32{console.current_buffer});
  CHECK(rex::u32{sdk.input_buffer_read_offset} == rex::u32{console.input_buffer_read_offset});
  CHECK(rex::u32{sdk.output_buffer_valid} == rex::u32{console.output_buffer_valid});
  CHECK(rex::u32{sdk.output_buffer_write_offset} == rex::u32{console.output_buffer_write_offset});
  CHECK(rex::u32{sdk.current_subframe} == rex::u32{console.current_subframe});
  CHECK(rex::u32{sdk.loop_count} == rex::u32{console.loop_count});
  CHECK(rex::u32{sdk.error_status} == rex::u32{console.error_status});
  CHECK(rex::u32{sdk.error_set} == rex::u32{console.error_set});
}

// The console blocks are in decode order, from the write offset around the ring.
void CheckOutput(std::span<const rex::u8> output, rex::u32 ring_blocks, rex::u32 first_block,
                 std::span<const rex::u8> console_blocks) {
  constexpr std::size_t kBlockBytes = rex::kernel::XMAContext::kOutputBytesPerBlock;
  constexpr std::size_t kSampleBytes = rex::kernel::XMAContext::kBytesPerSample;
  REQUIRE(ring_blocks > 0);
  REQUIRE(ring_blocks * kBlockBytes <= output.size());
  const std::size_t console_block_count = console_blocks.size() / kBlockBytes;
  REQUIRE(console_block_count <= ring_blocks);

  std::size_t sdk_block_count = 0;
  for (std::size_t block = 0; block < ring_blocks; ++block) {
    for (std::size_t i = block * kBlockBytes; i < (block + 1) * kBlockBytes; ++i) {
      if (!HoldsFill(output, i)) {
        ++sdk_block_count;
        break;
      }
    }
  }
  CHECK(sdk_block_count == console_block_count);

  std::vector<bool> console_wrote(output.size() / kBlockBytes);
  for (std::size_t block = 0; block < console_block_count; ++block) {
    console_wrote[(first_block + block) % ring_blocks] = true;
  }

  for (std::size_t sample = 0; sample < console_blocks.size() / kSampleBytes; ++sample) {
    const std::size_t at = sample * kSampleBytes;
    const std::size_t ring_block = (first_block + at / kBlockBytes) % ring_blocks;
    const std::size_t offset = ring_block * kBlockBytes + at % kBlockBytes;
    const int sdk = rex::memory::load_and_swap<rex::i16>(output.data() + offset);
    const int console = rex::memory::load_and_swap<rex::i16>(console_blocks.data() + at);
    if (std::abs(sdk - console) > kMaxSampleDifference) {
      CAPTURE(sample, ring_block, sdk, console);
      FAIL_CHECK("The first sample that differs from the console");
      break;
    }
  }

  for (std::size_t i = 0; i < output.size(); ++i) {
    if (!console_wrote[i / kBlockBytes] && !HoldsFill(output, i)) {
      CAPTURE(i);
      FAIL_CHECK("The first output byte written where the console wrote none");
      break;
    }
  }
}

std::vector<std::string> XMAFixtureNames() {
  std::vector<std::string> names;
  for (const auto& entry : std::filesystem::directory_iterator(rex::test::GetXMAFixtureFolder())) {
    if (entry.path().extension() == ".bin") {
      names.push_back(entry.path().filename().string());
    }
  }
  std::ranges::sort(names);
  return names;
}

struct XMAReplayContext {
  rex::u32 context = 0;
  GuestBytes last_context{};
  std::span<const rex::u8> last_work;
};

void ReplayXMACapture(const XMACapture& capture) {
  rex::test::KernelFixture fixture;
  auto decoder = MakeDecoder(fixture);
  auto* memory = StateOf(fixture.GetRuntime()).GetAddressSpace();

  const rex::u32 input = AllocPhysicalZero(memory, static_cast<rex::u32>(capture.input.size()));
  const rex::u32 output = AllocPhysicalZero(memory, kContextCount * kContextOutputBytes);
  const rex::u32 work = AllocPhysicalZero(memory, kContextCount * kWorkBufferBytes);
  std::memcpy(memory->TranslateVirtual(input), capture.input.data(), capture.input.size());

  const XMABufferAddresses addresses{memory->GetPhysicalAddress(input),
                                     memory->GetPhysicalAddress(output),
                                     memory->GetPhysicalAddress(work)};
  const std::span<rex::u8> guest_output(memory->TranslateVirtual<rex::u8*>(output),
                                        kContextCount * kContextOutputBytes);

  std::array<XMAReplayContext, kContextCount> replays{};
  for (std::size_t event_index = 0; event_index < capture.events.size(); ++event_index) {
    const XMAEvent& event = capture.events[event_index];
    CAPTURE(event_index, event.context);
    XMAReplayContext& replay = replays[event.context];
    // The work buffer address of a capture holds the part of its context.
    auto* guest_work = memory->TranslateVirtual<rex::u8*>(work) + event.context * kWorkBufferBytes;

    if (event.type == XMAEventType::kRelease) {
      decoder->ReleaseContext(replay.context);
      replay = {};
      continue;
    }
    if (event.type == XMAEventType::kInitialize) {
      if (!replay.context) {
        replay.context = decoder->AllocateContext();
        REQUIRE(replay.context != 0);
      }
      replay.last_context = ContextWithAddresses(event.after, addresses);
      replay.last_work = event.work_after;
      std::memcpy(memory->TranslateVirtual<rex::u8*>(replay.context), replay.last_context.data(),
                  replay.last_context.size());
      std::memcpy(guest_work, replay.last_work.data(), replay.last_work.size());
      continue;
    }

    REQUIRE((event.type == XMAEventType::kKick || event.type == XMAEventType::kClear));
    REQUIRE(replay.context != 0);
    auto* guest_context = memory->TranslateVirtual<rex::u8*>(replay.context);
    const rex::u32 context_physical = memory->GetPhysicalAddress(replay.context);
    ApplyTitleChanges(guest_context, replay.last_context,
                      ContextWithAddresses(event.before, addresses));
    ApplyTitleWork(guest_work, replay.last_work, event.work_before);
    FillOutput(guest_output);

    if (event.type == XMAEventType::kClear || (event.flags & kKickWithoutClear) == 0) {
      REQUIRE(decoder->SignalContext(kClearContextRegister, context_physical));
    }
    if (event.type == XMAEventType::kKick) {
      REQUIRE(decoder->SignalContext(kEnableContextRegister, context_physical));
      REQUIRE(decoder->SignalContext(kDisableContextRegister, context_physical));
    }

    CheckContext(guest_context, event.after);
    const rex::kernel::XMA_CONTEXT_DATA console_before(event.before.data());
    const std::size_t output_offset = event.context * kContextOutputBytes;
    CheckOutput(guest_output.subspan(output_offset, kContextOutputBytes),
                console_before.output_buffer_block_count, console_before.output_buffer_write_offset,
                event.blocks);
    for (std::size_t i = 0; i < guest_output.size(); ++i) {
      if (i / kContextOutputBytes != event.context && !HoldsFill(guest_output, i)) {
        CAPTURE(i);
        FAIL_CHECK("The first output byte written in the buffer of the other context");
        break;
      }
    }
    const rex::kernel::XMA_CONTEXT_DATA console_after(event.after.data());
    CheckWork(guest_work, event.work_after, 1u << console_after.is_stereo);

    replay.last_context = ContextWithAddresses(event.after, addresses);
    replay.last_work = event.work_after;
  }
}

}  // namespace

REX_TEST_CASE("The XMA decoder gives the context and samples of the console", "[kernel][xma]") {
  const std::vector<std::string> names = XMAFixtureNames();
  REQUIRE_FALSE(names.empty());
  for (const std::string& name : names) {
    DYNAMIC_SECTION(name) {
      const std::vector<rex::u8> file = ReadXMAFixture(name);
      ReplayXMACapture(ReadXMACapture(file));
    }
  }
}
