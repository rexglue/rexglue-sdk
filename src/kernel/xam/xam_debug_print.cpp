/**
 * @file        kernel/xam/xam_debug_print.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_debug_output.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/hook.h>
#include <rex/types.h>

namespace {

/** The highest level RtlDebugPrint writes, the initial value of XDebugOutLevel. */
constexpr u32 kDebugOutLevel = 2;

/** The bytes of text RtlDebugPrint formats, the terminator included. */
constexpr size_t kDebugPrintBufferSize = 260;

constexpr std::array<std::string_view, kDebugOutLevel + 1> kLevelNames = {"!!!", "ERR", "WRN"};

}  // namespace

REX_HOOK_RAW(__imp__RtlDebugPrint) {
  const u32 level = ctx.r3.u32;
  if (level > kDebugOutLevel) {
    return;
  }
  ctx.r3.u64 = 0;
  rex::kernel::ITitleDebugOutput& output = rex::kernel::GetCurrentRuntime().GetDebugOutput();
  if (!output.IsEnabled() || ctx.r5.u32 == 0) {
    return;
  }
  const rex::kernel::ThreadState* thread =
      ctx.thread_state ? ctx.thread_state : rex::kernel::ThreadState::Get();
  const rex::kernel::GuestAddressSpace* memory = thread ? thread->GetAddressSpace() : nullptr;
  if (!memory) {
    return;
  }
  const rex::kernel::MemoryView view(*memory);
  const std::optional<std::string_view> component = view.TryGetCString(ctx.r4.u32);
  const auto text = rex::kernel::PrintfCall::FromVarArgs(ctx, 2).Format(kDebugPrintBufferSize - 1);
  if (!text) {
    return;
  }
  std::string line(kLevelNames[level]);
  line.push_back('[');
  line.append(component ? *component : std::string_view("(null)"));
  line.append("]: ");
  line.append(*text);
  line.push_back('\n');
  output.Write(line, output.GetEncoding());
}
