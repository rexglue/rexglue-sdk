#include <csetjmp>
#include <cstdlib>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>

#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>
#include <rex/ppc/recompiled_code.h>

#include "ppc/kernel_hook.h"

namespace rex::ppc {

void Trap(PPCContext& ctx, u8* /*base*/, u16 trap_type) {
  switch (trap_type) {
    case 20:
    case 26: {
      detail::WriteDebugText(ctx.r3.u32, ctx.r4.u16);
      break;
    }
    case 0:
    case 22:
      REXCPU_WARN("tw/td trap hit (type {})", trap_type);
      break;
    case 25:
      break;
    default:
      REXCPU_WARN("Unknown trap type {}", trap_type);
      break;
  }
}

namespace {

// One table for all threads. A fiber can call setjmp on one thread and longjmp on another.
struct JumpBufferTable {
  std::mutex mutex;
  std::unordered_map<u32, std::jmp_buf> buffers; /**< Keyed by the guest buffer address. */
};

JumpBufferTable& GetJumpBufferTable() {
  static JumpBufferTable table;
  return table;
}

}  // namespace

std::jmp_buf& GetJumpBuffer(u32 address) {
  JumpBufferTable& table = GetJumpBufferTable();
  std::lock_guard lock(table.mutex);
  return table.buffers[address];
}

void LongJump(u32 address, int value) {
  JumpBufferTable& table = GetJumpBufferTable();
  std::jmp_buf* target = nullptr;
  {
    std::lock_guard lock(table.mutex);
    if (const auto it = table.buffers.find(address); it != table.buffers.end()) {
      target = &it->second;
    }
  }
  if (target) {
    std::longjmp(*target, value);
  }
  std::abort();
}

void UnimplementedInstruction(const char* opcode) {
  throw std::runtime_error(std::string("Unimplemented PPC instruction: ") + opcode);
}

void ReportUnsetAddress(const char* name) {
  REXCPU_FATAL("the guest address {} was read before Load", name);
}

void ReportUnboundCall(PPCContext& ctx, u8* /*base*/) {
  REXCPU_FATAL(
      "A guest function was called by name before Load, from guest address {:08X} and host "
      "address {}",
      ctx.lr, __builtin_return_address(0));
}

}  // namespace rex::ppc
