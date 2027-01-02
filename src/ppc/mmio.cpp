#include <rex/logging/log_category.h>
#include <rex/ppc/mmio.h>

#include <atomic>
#include <cstddef>
#include <format>
#include <string>
#include <string_view>

#include <rex/assert.h>

namespace rex::ppc {

namespace {

std::atomic_flag g_null_warned[2];

std::string_view BlockName(MMIOBlock block) {
  return block == MMIOBlock::kGPU ? "GPU" : "APU";
}

void WarnNullHandler(u32 address, bool is_write) {
  const MMIOBlock block = MMIOBlockOf(address).value_or(MMIOBlock::kGPU);
  if (!g_null_warned[static_cast<size_t>(block)].test_and_set(std::memory_order_relaxed)) {
    REXLOG_WARN("No {} handler is attached, the {} of 0x{:08X} {}", BlockName(block),
                is_write ? "write" : "read", address, is_write ? "is dropped" : "returns 0");
  }
}

u32 NullRead(void*, u32 address) {
  WarnNullHandler(address, false);
  return 0;
}

void NullWrite(void*, u32 address, u32) {
  WarnNullHandler(address, true);
}

constexpr MMIOHandler kNullHandler{nullptr, NullRead, NullWrite};

constinit MMIOHandler g_handlers[2]{kNullHandler, kNullHandler};

MMIOHandler& Slot(MMIOBlock block) {
  return g_handlers[static_cast<size_t>(block)];
}

}  // namespace

namespace detail {

MMIOHandler* GetMMIOSlots() noexcept {
  return g_handlers;
}

}  // namespace detail

u32 MMIOLoad32(u32 address) {
  const auto block = MMIOBlockOf(address);
  if (!block) {
    return 0;
  }
  const MMIOHandler& slot = Slot(*block);
  return slot.read(slot.context, address);
}

void MMIOStore32(u32 address, u32 value) {
  const auto block = MMIOBlockOf(address);
  if (!block) {
    return;
  }
  const MMIOHandler& slot = Slot(*block);
  slot.write(slot.context, address, value);
}

u8 MMIOLoad8(u32 address) {
  const u32 shift = (3 - (address & 3)) * 8;
  return static_cast<u8>(MMIOLoad32(address & ~3u) >> shift);
}

u16 MMIOLoad16(u32 address) {
  const u32 shift = (2 - (address & 2)) * 8;
  return static_cast<u16>(MMIOLoad32(address & ~3u) >> shift);
}

void AbortNarrowMMIOStore(u32 address, u32 size) {
  const std::string message = std::format(
      "A {} byte store to the register at 0x{:08X} is narrower than the register", size, address);
  REX_FATAL("{}", message);
}

void AttachMMIO(MMIOBlock block, const MMIOHandler& handler) {
  if (!handler.read || !handler.write) {
    REXLOG_ERROR("Refused a {} handler with no read or no write function", BlockName(block));
    return;
  }
  Slot(block) = handler;
}

void DetachMMIO(MMIOBlock block, const void* context) {
  MMIOHandler& slot = Slot(block);
  if (slot.context == context) {
    slot = kNullHandler;
  }
}

}  // namespace rex::ppc
