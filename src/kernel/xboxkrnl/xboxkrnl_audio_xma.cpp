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

#include <array>
#include <bit>

#include <rex/memory/mapped_ptr.h>
#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/status.h>

#include "kernel/apu.h"
#include "kernel/xma/decoder.h"
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

using rex::kernel::XMA_CONTEXT_DATA;

namespace {

kernel::XMADecoder* GetXMADecoder(TitleRuntime& runtime) {
  kernel::APU* apu = StateOf(runtime).GetAPU();
  return apu ? &apu->GetXMADecoder() : nullptr;
}

}  // namespace

u32 XMACreateContext_entry(MappedU32 context_out_ptr) {
  REXKRNL_DEV("XMACreateContext called!");
  auto* xma_decoder = GetXMADecoder(kernel::GetCurrentRuntime());
  if (!xma_decoder) {
    return X_STATUS_NO_MEMORY;
  }
  u32 context_ptr = xma_decoder->AllocateContext();
  *context_out_ptr = context_ptr;
  if (!context_ptr) {
    return X_STATUS_NO_MEMORY;
  }
  return X_STATUS_SUCCESS;
}

u32 XMAReleaseContext_entry(MappedVoid context_ptr) {
  auto* xma_decoder = GetXMADecoder(kernel::GetCurrentRuntime());
  if (!xma_decoder) {
    return 0;
  }
  xma_decoder->ReleaseContext(context_ptr.GetGuestAddress());
  return 0;
}

void StoreXMAContextIndexedRegister(TitleRuntime& runtime, u32 base_reg, u32 context_ptr) {
  u32 context_physical_address =
      StateOf(runtime).GetAddressSpace()->GetPhysicalAddress(context_ptr);
  auto* xma_decoder = GetXMADecoder(runtime);
  if (xma_decoder) {
    xma_decoder->SignalContext(base_reg, context_physical_address);
  }
}

struct XMA_CONTEXT_INIT {
  be_u32 input_buffer_0_ptr;
  be_u32 input_buffer_0_packet_count;
  be_u32 input_buffer_1_ptr;
  be_u32 input_buffer_1_packet_count;
  be_u32 input_buffer_read_offset;
  be_u32 output_buffer_ptr;
  be_u32 output_buffer_block_count;
  be_u32 work_buffer_ptr;
  be_u32 subframe_decode_count;
  be_u32 channel_count;
  be_u32 sample_rate;
  XMA_LOOP_DATA loop_data;
};
REX_STATIC_ASSERT_SIZE(XMA_CONTEXT_INIT, 56);

u32 XMAInitializeContext_entry(MappedVoid context_ptr, GuestPtrT<XMA_CONTEXT_INIT> context_init) {
  // Input buffers may be null.
  u32 input_buffer_0_guest_ptr = context_init->input_buffer_0_ptr;
  u32 input_buffer_0_physical_address = 0;
  if (input_buffer_0_guest_ptr) {
    input_buffer_0_physical_address =
        kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(input_buffer_0_guest_ptr);
    REX_ASSERT(input_buffer_0_physical_address != UINT32_MAX);
    if (input_buffer_0_physical_address == UINT32_MAX) {
      REXKRNL_FAIL(X_E_FALSE, "XMAInitializeContext: Invalid input buffer 0 virtual address {:08X}",
                   input_buffer_0_guest_ptr);
    }
  }
  u32 input_buffer_1_guest_ptr = context_init->input_buffer_1_ptr;
  u32 input_buffer_1_physical_address = 0;
  if (input_buffer_1_guest_ptr) {
    input_buffer_1_physical_address =
        kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(input_buffer_1_guest_ptr);
    REX_ASSERT(input_buffer_1_physical_address != UINT32_MAX);
    if (input_buffer_1_physical_address == UINT32_MAX) {
      REXKRNL_FAIL(X_E_FALSE, "XMAInitializeContext: Invalid input buffer 1 virtual address {:08X}",
                   input_buffer_1_guest_ptr);
    }
  }
  u32 output_buffer_guest_ptr = context_init->output_buffer_ptr;
  REX_ASSERT(output_buffer_guest_ptr != 0);
  u32 output_buffer_physical_address =
      kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(output_buffer_guest_ptr);
  REX_ASSERT(output_buffer_physical_address != UINT32_MAX);
  if (output_buffer_physical_address == UINT32_MAX) {
    REXKRNL_FAIL(X_E_FALSE, "XMAInitializeContext: Invalid output buffer virtual address {:08X}",
                 output_buffer_guest_ptr);
  }

  u32 work_buffer_guest_ptr = context_init->work_buffer_ptr;
  u32 work_buffer_physical_address = 0;
  if (work_buffer_guest_ptr) {
    work_buffer_physical_address =
        kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(work_buffer_guest_ptr);
    REX_ASSERT(work_buffer_physical_address != UINT32_MAX);
    if (work_buffer_physical_address == UINT32_MAX) {
      REXKRNL_FAIL(X_E_FALSE, "XMAInitializeContext: Invalid work buffer virtual address {:08X}",
                   work_buffer_guest_ptr);
    }
  }

  const std::array<u8, sizeof(XMA_CONTEXT_DATA)> zeroed{};
  XMA_CONTEXT_DATA context(zeroed.data());

  context.input_buffer_0_ptr = input_buffer_0_physical_address;
  context.input_buffer_0_packet_count = context_init->input_buffer_0_packet_count;
  context.input_buffer_1_ptr = input_buffer_1_physical_address;
  context.input_buffer_1_packet_count = context_init->input_buffer_1_packet_count;
  context.input_buffer_read_offset = context_init->input_buffer_read_offset;
  context.output_buffer_ptr = output_buffer_physical_address;
  context.output_buffer_block_count = context_init->output_buffer_block_count;
  context.work_buffer_ptr = work_buffer_physical_address;

  context.subframe_decode_count = context_init->subframe_decode_count;
  context.is_stereo = context_init->channel_count >= 1;
  context.sample_rate = context_init->sample_rate;

  context.SetLoopData(context_init->loop_data);

  // A running decode would write its fields over the new context.
  auto* xma_decoder = GetXMADecoder(kernel::GetCurrentRuntime());
  if (!xma_decoder || !xma_decoder->InitializeContext(context_ptr.GetGuestAddress(), context)) {
    context.Store(context_ptr);
  }

  return 0;
}

u32 XMASetLoopData_entry(MappedVoid context_ptr, GuestPtrT<XMA_LOOP_DATA> loop_data) {
  // The count goes last, after the loop points it enables.
  for (size_t index : {size_t{3}, size_t{4}, size_t{1}, size_t{0}}) {
    ChangeXMAContextDword(context_ptr, index,
                          [&](XMA_CONTEXT_DATA& context) { context.SetLoopData(*loop_data); });
  }

  return 0;
}

u32 XMAGetInputBufferReadOffset_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.input_buffer_read_offset;
}

u32 XMASetInputBufferReadOffset_entry(MappedVoid context_ptr, u32 value) {
  ChangeXMAContextDword(
      context_ptr, 2, [&](XMA_CONTEXT_DATA& context) { context.input_buffer_read_offset = value; });

  return 0;
}

u32 XMASetInputBuffer0_entry(MappedVoid context_ptr, MappedVoid buffer, u32 packet_count) {
  u32 buffer_physical_address =
      kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(buffer.GetGuestAddress());
  REX_ASSERT(buffer_physical_address != UINT32_MAX);
  if (buffer_physical_address == UINT32_MAX) {
    REXKRNL_FAIL(X_E_FALSE, "XMASetInputBuffer0: Invalid buffer virtual address {:08X}",
                 buffer.GetGuestAddress());
  }

  ChangeXMAContextDword(context_ptr, 5, [&](XMA_CONTEXT_DATA& context) {
    context.input_buffer_0_ptr = buffer_physical_address;
  });
  ChangeXMAContextDword(context_ptr, 0, [&](XMA_CONTEXT_DATA& context) {
    context.input_buffer_0_packet_count = packet_count;
  });

  return 0;
}

u32 XMAIsInputBuffer0Valid_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.input_buffer_0_valid;
}

u32 XMASetInputBuffer0Valid_entry(MappedVoid context_ptr) {
  ChangeXMAContextDword(context_ptr, 0,
                        [&](XMA_CONTEXT_DATA& context) { context.input_buffer_0_valid = 1; });

  return 0;
}

u32 XMASetInputBuffer1_entry(MappedVoid context_ptr, MappedVoid buffer, u32 packet_count) {
  u32 buffer_physical_address =
      kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(buffer.GetGuestAddress());
  REX_ASSERT(buffer_physical_address != UINT32_MAX);
  if (buffer_physical_address == UINT32_MAX) {
    REXKRNL_FAIL(X_E_FALSE, "XMASetInputBuffer1: Invalid buffer virtual address {:08X}",
                 buffer.GetGuestAddress());
  }

  ChangeXMAContextDword(context_ptr, 6, [&](XMA_CONTEXT_DATA& context) {
    context.input_buffer_1_ptr = buffer_physical_address;
  });
  ChangeXMAContextDword(context_ptr, 1, [&](XMA_CONTEXT_DATA& context) {
    context.input_buffer_1_packet_count = packet_count;
  });

  return 0;
}

u32 XMAIsInputBuffer1Valid_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.input_buffer_1_valid;
}

u32 XMASetInputBuffer1Valid_entry(MappedVoid context_ptr) {
  ChangeXMAContextDword(context_ptr, 0,
                        [&](XMA_CONTEXT_DATA& context) { context.input_buffer_1_valid = 1; });

  return 0;
}

u32 XMAIsOutputBufferValid_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.output_buffer_valid;
}

u32 XMASetOutputBufferValid_entry(MappedVoid context_ptr) {
  ChangeXMAContextDword(context_ptr, 1,
                        [&](XMA_CONTEXT_DATA& context) { context.output_buffer_valid = 1; });

  return 0;
}

u32 XMAGetOutputBufferReadOffset_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.output_buffer_read_offset;
}

u32 XMASetOutputBufferReadOffset_entry(MappedVoid context_ptr, u32 value) {
  ChangeXMAContextDword(context_ptr, 9, [&](XMA_CONTEXT_DATA& context) {
    context.output_buffer_read_offset = value;
  });

  return 0;
}

u32 XMAGetOutputBufferWriteOffset_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.output_buffer_write_offset;
}

u32 XMAGetPacketMetadata_entry(MappedVoid context_ptr) {
  XMA_CONTEXT_DATA context(context_ptr);
  return context.packet_metadata;
}

u32 XMAEnableContext_entry(MappedVoid context_ptr) {
  StoreXMAContextIndexedRegister(kernel::GetCurrentRuntime(), 0x1940,
                                 context_ptr.GetGuestAddress());
  return 0;
}

u32 XMADisableContext_entry(MappedVoid context_ptr, u32 wait) {
  X_HRESULT result = X_E_SUCCESS;
  if (wait) {
    StoreXMAContextIndexedRegister(kernel::GetCurrentRuntime(), 0x1A40,
                                   context_ptr.GetGuestAddress());
  } else if (auto* xma_decoder = GetXMADecoder(kernel::GetCurrentRuntime());
             xma_decoder &&
             !xma_decoder->DisableContextWithoutWait(context_ptr.GetGuestAddress())) {
    result = X_E_FALSE;
  }
  return result;
}

u32 XMABlockWhileInUse_entry(MappedVoid context_ptr) {
  auto* xma_decoder = GetXMADecoder(kernel::GetCurrentRuntime());
  if (xma_decoder) {
    xma_decoder->BlockOnContext(context_ptr.GetGuestAddress(), false);
  }
  return 0;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__XMACreateContext, rex::kernel::xboxkrnl::XMACreateContext_entry)
REX_EXPORT(__imp__XMAReleaseContext, rex::kernel::xboxkrnl::XMAReleaseContext_entry)
REX_EXPORT(__imp__XMAInitializeContext, rex::kernel::xboxkrnl::XMAInitializeContext_entry)
REX_EXPORT(__imp__XMASetLoopData, rex::kernel::xboxkrnl::XMASetLoopData_entry)
REX_EXPORT(__imp__XMAGetInputBufferReadOffset,
           rex::kernel::xboxkrnl::XMAGetInputBufferReadOffset_entry)
REX_EXPORT(__imp__XMASetInputBufferReadOffset,
           rex::kernel::xboxkrnl::XMASetInputBufferReadOffset_entry)
REX_EXPORT(__imp__XMASetInputBuffer0, rex::kernel::xboxkrnl::XMASetInputBuffer0_entry)
REX_EXPORT(__imp__XMAIsInputBuffer0Valid, rex::kernel::xboxkrnl::XMAIsInputBuffer0Valid_entry)
REX_EXPORT(__imp__XMASetInputBuffer0Valid, rex::kernel::xboxkrnl::XMASetInputBuffer0Valid_entry)
REX_EXPORT(__imp__XMASetInputBuffer1, rex::kernel::xboxkrnl::XMASetInputBuffer1_entry)
REX_EXPORT(__imp__XMAIsInputBuffer1Valid, rex::kernel::xboxkrnl::XMAIsInputBuffer1Valid_entry)
REX_EXPORT(__imp__XMASetInputBuffer1Valid, rex::kernel::xboxkrnl::XMASetInputBuffer1Valid_entry)
REX_EXPORT(__imp__XMAIsOutputBufferValid, rex::kernel::xboxkrnl::XMAIsOutputBufferValid_entry)
REX_EXPORT(__imp__XMASetOutputBufferValid, rex::kernel::xboxkrnl::XMASetOutputBufferValid_entry)
REX_EXPORT(__imp__XMAGetOutputBufferReadOffset,
           rex::kernel::xboxkrnl::XMAGetOutputBufferReadOffset_entry)
REX_EXPORT(__imp__XMASetOutputBufferReadOffset,
           rex::kernel::xboxkrnl::XMASetOutputBufferReadOffset_entry)
REX_EXPORT(__imp__XMAGetOutputBufferWriteOffset,
           rex::kernel::xboxkrnl::XMAGetOutputBufferWriteOffset_entry)
REX_EXPORT(__imp__XMAGetPacketMetadata, rex::kernel::xboxkrnl::XMAGetPacketMetadata_entry)
REX_EXPORT(__imp__XMAEnableContext, rex::kernel::xboxkrnl::XMAEnableContext_entry)
REX_EXPORT(__imp__XMADisableContext, rex::kernel::xboxkrnl::XMADisableContext_entry)
REX_EXPORT(__imp__XMABlockWhileInUse, rex::kernel::xboxkrnl::XMABlockWhileInUse_entry)
