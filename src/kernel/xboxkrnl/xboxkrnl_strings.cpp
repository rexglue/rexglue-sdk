/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstring>

#include <rex/memory/endian.h>
#include <rex/ppc/hook.h>
#include "kernel/title_debug_output.h"
#include "kernel/xboxkrnl/format.h"

using rex::kernel::xboxkrnl::detail::ArrayArgList;
using rex::kernel::xboxkrnl::detail::DirectMemory;
using rex::kernel::xboxkrnl::detail::FormatCore;
using rex::kernel::xboxkrnl::detail::StackArgList;
using rex::kernel::xboxkrnl::detail::StringFormatData;
using rex::kernel::xboxkrnl::detail::WideCountFormatData;
using rex::kernel::xboxkrnl::detail::WideStringFormatData;
using rex::memory::GuestToHostPointer;

REX_HOOK_RAW(__imp__DbgPrint) {
  if (ctx.r3.u32 != 0) {
    rex::kernel::WritePrintf(ctx, 0);
  }
  ctx.r3.u64 = 0;
}

REX_HOOK_RAW(__imp__XamDbgPrint) {
  if (ctx.r3.u32 != 0) {
    rex::kernel::WritePrintf(ctx, 0);
  }
  ctx.r3.u64 = 0;
}

REX_HOOK_RAW(__imp__sprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  u32 format_ptr = ctx.r4.u32;

  if (buffer_ptr == 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u8*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u8*>(base, format_ptr);

  StackArgList args(ctx, base, 2);
  StringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, false);
  if (count <= 0) {
    buffer[0] = '\0';
  } else {
    std::memcpy(buffer, data.GetOutput().c_str(), count);
    buffer[count] = '\0';
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp___snprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  i32 buffer_count = static_cast<i32>(ctx.r4.u32);
  u32 format_ptr = ctx.r5.u32;

  if (buffer_ptr == 0 || buffer_count <= 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u8*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u8*>(base, format_ptr);

  StackArgList args(ctx, base, 3);
  StringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, false);
  if (count < 0) {
    if (buffer_count > 0) {
      buffer[0] = '\0';
    }
  } else if (count <= buffer_count) {
    std::memcpy(buffer, data.GetOutput().c_str(), count);
    if (count < buffer_count) {
      buffer[count] = '\0';
    }
  } else {
    std::memcpy(buffer, data.GetOutput().c_str(), buffer_count);
    count = -1;
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp__swprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  u32 format_ptr = ctx.r4.u32;

  if (buffer_ptr == 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u16*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u16*>(base, format_ptr);

  StackArgList args(ctx, base, 2);
  WideStringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, true);
  if (count <= 0) {
    buffer[0] = '\0';
  } else {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               count);
    buffer[count] = '\0';
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp___snwprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  i32 buffer_count = static_cast<i32>(ctx.r4.u32);
  u32 format_ptr = ctx.r5.u32;

  if (buffer_ptr == 0 || buffer_count <= 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u16*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u16*>(base, format_ptr);

  StackArgList args(ctx, base, 3);
  WideStringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, true);
  if (count < 0) {
    if (buffer_count > 0) {
      buffer[0] = '\0';
    }
  } else if (count <= buffer_count) {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               count);
    if (count < buffer_count) {
      buffer[count] = '\0';
    }
  } else {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               buffer_count);
    count = -1;
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp__vsprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  u32 format_ptr = ctx.r4.u32;
  u32 arg_ptr = ctx.r5.u32;

  if (buffer_ptr == 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u8*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u8*>(base, format_ptr);

  ArrayArgList args(base, arg_ptr);
  StringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, false);
  if (count <= 0) {
    buffer[0] = '\0';
  } else {
    std::memcpy(buffer, data.GetOutput().c_str(), count);
    buffer[count] = '\0';
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp___vsnprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  i32 buffer_count = static_cast<i32>(ctx.r4.u32);
  u32 format_ptr = ctx.r5.u32;
  u32 arg_ptr = ctx.r6.u32;

  if ((buffer_ptr != 0 && buffer_count < 0) || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto format = GuestToHostPointer<const u8*>(base, format_ptr);

  ArrayArgList args(base, arg_ptr);
  StringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, false);
  if (buffer_ptr == 0) {
    ctx.r3.u64 = count;
    return;
  }

  auto buffer = GuestToHostPointer<u8*>(base, buffer_ptr);
  if (count < 0) {
    if (buffer_count > 0) {
      buffer[0] = '\0';
    }
  } else if (count <= buffer_count) {
    std::memcpy(buffer, data.GetOutput().c_str(), count);
    if (count < buffer_count) {
      buffer[count] = '\0';
    }
  } else {
    std::memcpy(buffer, data.GetOutput().c_str(), buffer_count);
    count = -1;
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp__vswprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  u32 format_ptr = ctx.r4.u32;
  u32 arg_ptr = ctx.r5.u32;

  if (buffer_ptr == 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u16*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u16*>(base, format_ptr);

  ArrayArgList args(base, arg_ptr);
  WideStringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, true);
  if (count <= 0) {
    buffer[0] = '\0';
  } else {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               count);
    buffer[count] = '\0';
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp___vsnwprintf) {
  u32 buffer_ptr = ctx.r3.u32;
  i32 buffer_count = static_cast<i32>(ctx.r4.u32);
  u32 format_ptr = ctx.r5.u32;
  u32 arg_ptr = ctx.r6.u32;

  if (buffer_ptr == 0 || buffer_count < 0 || format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto buffer = GuestToHostPointer<u16*>(base, buffer_ptr);
  auto format = GuestToHostPointer<const u16*>(base, format_ptr);

  ArrayArgList args(base, arg_ptr);
  WideStringFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, true);
  if (count < 0) {
    if (buffer_count > 0) {
      buffer[0] = '\0';
    }
  } else if (count <= buffer_count) {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               count);
    if (count < buffer_count) {
      buffer[count] = '\0';
    }
  } else {
    rex::memory::copy_and_swap(buffer, reinterpret_cast<const u16*>(data.GetOutput().c_str()),
                               buffer_count);
    count = -1;
  }
  ctx.r3.u64 = count;
}

REX_HOOK_RAW(__imp___vscwprintf) {
  u32 format_ptr = ctx.r3.u32;
  u32 arg_ptr = ctx.r4.u32;

  if (format_ptr == 0) {
    ctx.r3.u64 = static_cast<u64>(-1);
    return;
  }

  auto format = GuestToHostPointer<const u16*>(base, format_ptr);

  ArrayArgList args(base, arg_ptr);
  WideCountFormatData data(format);

  DirectMemory memory(base);
  i32 count = FormatCore(memory, data, args, true);
  REX_ASSERT(count < 0 || data.GetCount() == count);
  ctx.r3.u64 = count;
}

REX_EXPORT_STUB(__imp___scprintf);
REX_EXPORT_STUB(__imp___scwprintf);
REX_EXPORT_STUB(__imp___vscprintf);
