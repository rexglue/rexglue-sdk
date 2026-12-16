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
#include <atomic>
#include <string>

#include <rex/kernel/types/memory.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/title.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/logging/log_category.h>
#include "kernel/categories.h"
#include <rex/ppc/hook.h>
#include <rex/types.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/string/text.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/types/status.h>
#include "kernel/xboxkrnl/video_export.h"
#include "kernel/title_state.h"
#include "kernel/kernel.h"

namespace {
/** Display gamma type, 0 linear, 1 sRGB (CRT), 2 BT.709 (HDTV) or 3 power. */
constexpr u32 kDisplayGammaType = 2;
constexpr f64 kDisplayGammaPower = 2.22222233;

}  // namespace

namespace rex::kernel::xboxkrnl {
using namespace rex::kernel;

REX_EXPORT_STUB(__imp__VdBlockUntilGUIIdle);
REX_EXPORT_STUB(__imp__VdDisplayFatalError);
REX_EXPORT_STUB(__imp__VdEnableClosedCaption);
REX_EXPORT_STUB(__imp__VdEnableDisablePowerSavingMode);
REX_EXPORT_STUB(__imp__VdGenerateGPUCSCCoefficients);
REX_EXPORT_STUB(__imp__VdGetClosedCaptionReadyStatus);
REX_EXPORT_STUB(__imp__VdGetDisplayModeOverride);
REX_EXPORT_STUB(__imp__VdInitializeScaler);
REX_EXPORT_STUB(__imp__VdQuerySystemCommandBuffer);
REX_EXPORT_STUB(__imp__VdReadDVERegisterUlong);
REX_EXPORT_STUB(__imp__VdReadWriteHSIOCalibrationFlag);
REX_EXPORT_STUB(__imp__VdRegisterGraphicsNotification);
REX_EXPORT_STUB(__imp__VdRegisterXamGraphicsNotification);
REX_EXPORT_STUB(__imp__VdSendClosedCaptionData);
REX_EXPORT_STUB(__imp__VdSetCGMSOption);
REX_EXPORT_STUB(__imp__VdSetColorProfileAdjustment);
REX_EXPORT_STUB(__imp__VdSetCscMatricesOverride);
REX_EXPORT_STUB(__imp__VdSetHDCPOption);
REX_EXPORT_STUB(__imp__VdSetMacrovisionOption);
REX_EXPORT_STUB(__imp__VdSetSystemCommandBuffer);
REX_EXPORT_STUB(__imp__VdSetWSSData);
REX_EXPORT_STUB(__imp__VdSetWSSOption);
REX_EXPORT_STUB(__imp__VdTurnDisplayOff);
REX_EXPORT_STUB(__imp__VdTurnDisplayOn);
REX_EXPORT_STUB(__imp__VdWriteDVERegisterUlong);
REX_EXPORT_STUB(__imp__VdInitializeEDRAM);
REX_EXPORT_STUB(__imp__VdReadEEDIDBlock);
REX_EXPORT_STUB(__imp__VdEnumerateVideoModes);
REX_EXPORT_STUB(__imp__VdEnableHDCP);
REX_EXPORT_STUB(__imp__VdRegisterHDCPNotification);
REX_EXPORT_STUB(__imp__VdGetDisplayDiscoveryData);
REX_EXPORT_STUB(__imp__VdStartDisplayDiscovery);
REX_EXPORT_STUB(__imp__VdSetHDCPRevocationList);
REX_EXPORT_STUB(__imp__VdEnableWMAProOverHDMI);
REX_EXPORT_STUB(__imp__VdQueryRealVideoMode);
REX_EXPORT_STUB(__imp__VdSetCGMSState);
REX_EXPORT_STUB(__imp__VdSetSCMSState);
REX_EXPORT_STUB(__imp__VdGetOption);
REX_EXPORT_STUB(__imp__VdSetOption);
REX_EXPORT_STUB(__imp__VdQueryVideoCapabilities);
REX_EXPORT_STUB(__imp__VdGet3dVideoFormat);
REX_EXPORT_STUB(__imp__VdGetWSS2Data);
REX_EXPORT_STUB(__imp__VdSet3dVideoFormat);
REX_EXPORT_STUB(__imp__VdSetWSS2Data);
REX_EXPORT_STUB(__imp__VdSetStudioRGBMode);

void VdGetCurrentDisplayGamma_entry(MappedU32 type_ptr, MappedF32 power_ptr) {
  *type_ptr = kDisplayGammaType;
  *power_ptr = static_cast<f32>(kDisplayGammaPower);
}

struct X_D3DPRIVATE_RECT {
  be_u32 x1;
  be_u32 y1;
  be_u32 x2;
  be_u32 y2;
};
REX_STATIC_ASSERT_SIZE(X_D3DPRIVATE_RECT, 0x10);

struct X_D3DFILTER_PARAMETERS {
  be_f32 nyquist;
  be_f32 flicker_filter;
  be_f32 beta;
};
REX_STATIC_ASSERT_SIZE(X_D3DFILTER_PARAMETERS, 0xC);

struct X_D3DPRIVATE_SCALER_PARAMETERS {
  X_D3DPRIVATE_RECT scaler_source_rect;
  be_u32 scaled_output_width;
  be_u32 scaled_output_height;
  be_u32 vertical_filter_type;
  X_D3DFILTER_PARAMETERS vertical_filter_parameters;
  be_u32 horizontal_filter_type;
  X_D3DFILTER_PARAMETERS horizontal_filter_parameters;
};
REX_STATIC_ASSERT_SIZE(X_D3DPRIVATE_SCALER_PARAMETERS, 0x38);

struct X_DISPLAY_INFO {
  be_u16 front_buffer_width;
  be_u16 front_buffer_height;
  u8 front_buffer_color_format;
  u8 front_buffer_pixel_format;
  X_D3DPRIVATE_SCALER_PARAMETERS scaler_parameters;
  be_u16 display_window_overscan_left;
  be_u16 display_window_overscan_top;
  be_u16 display_window_overscan_right;
  be_u16 display_window_overscan_bottom;
  be_u16 display_width;
  be_u16 display_height;
  be_f32 display_refresh_rate;
  be_u32 display_interlaced;
  u8 display_color_format;
  be_u16 actual_display_width;
};
REX_STATIC_ASSERT_SIZE(X_DISPLAY_INFO, 0x58);

void VdGetCurrentDisplayInformation_entry(GuestPtrT<X_DISPLAY_INFO> display_info) {
  X_VIDEO_MODE mode;
  VdQueryVideoMode(&mode);
  display_info.Zero();
  display_info->front_buffer_width = static_cast<u16>(mode.display_width);
  display_info->front_buffer_height = static_cast<u16>(mode.display_height);

  display_info->scaler_parameters.scaler_source_rect.x2 = mode.display_width;
  display_info->scaler_parameters.scaler_source_rect.y2 = mode.display_height;
  display_info->scaler_parameters.scaled_output_width = mode.display_width;
  display_info->scaler_parameters.scaled_output_height = mode.display_height;
  display_info->scaler_parameters.horizontal_filter_type = 1;
  display_info->scaler_parameters.vertical_filter_type = 1;

  u16 overscan_x = static_cast<u16>(static_cast<u32>(mode.display_width) / 4);
  u16 overscan_y = static_cast<u16>(static_cast<u32>(mode.display_height) / 4);
  display_info->display_window_overscan_left = overscan_x;
  display_info->display_window_overscan_top = overscan_y;
  display_info->display_window_overscan_right = overscan_x;
  display_info->display_window_overscan_bottom = overscan_y;
  display_info->display_width = static_cast<u16>(mode.display_width);
  display_info->display_height = static_cast<u16>(mode.display_height);
  display_info->display_refresh_rate = mode.refresh_rate;
  display_info->actual_display_width = static_cast<u16>(mode.display_width);
}

void VdQueryVideoMode(X_VIDEO_MODE* video_mode) {
  FillXVideoMode(kernel::GetCurrentState().GetVideoMode(), *video_mode);
}

void VdQueryVideoMode_entry(GuestPtrT<X_VIDEO_MODE> video_mode) {
  VdQueryVideoMode(video_mode);
}

u32 VdQueryVideoFlags_entry() {
  X_VIDEO_MODE mode;
  VdQueryVideoMode(&mode);

  u32 flags = 0;
  flags |= mode.is_widescreen ? 1 : 0;
  flags |= mode.display_width >= 1024 ? 2 : 0;
  flags |= mode.display_width >= 1920 ? 4 : 0;

  return flags;
}

/**
 * Bit 1 of the flags is set when the resolution is 720x480 or 720x576. Bit 27 is set when the
 * texture format is k_2_10_10_10 or k_2_10_10_10_AS_16_16_16_16. Bits 28 to 29 select the color
 * space, 0 for RGB.
 */
u32 VdSetDisplayMode_entry([[maybe_unused]] u32 flags) {
  return 0;
}

/**
 * Ignores the display mode override.
 *
 * @param unk0 Unused.
 * @param unk1 Unused.
 * @param refresh_rate Values 0, 50 or 59.9.
 * @param unk3 Unused.
 * @param unk4 Unused.
 * @return Always 0.
 */
u32 VdSetDisplayModeOverride_entry([[maybe_unused]] u32 unk0, [[maybe_unused]] u32 unk1,
                                   [[maybe_unused]] f64 refresh_rate, [[maybe_unused]] u32 unk3,
                                   [[maybe_unused]] u32 unk4) {
  return 0;
}

/**
 * Accepts the engine setup without starting anything.
 *
 * @param unk0 Always 0x4F810000.
 * @param callback The cleanup function.
 * @param arg Unused.
 * @param pfp_ptr Unused.
 * @param me_ptr Unused.
 * @return Always 1.
 */
u32 VdInitializeEngines_entry([[maybe_unused]] u32 unk0, [[maybe_unused]] u32 callback,
                              [[maybe_unused]] MappedVoid arg, [[maybe_unused]] MappedU32 pfp_ptr,
                              [[maybe_unused]] MappedU32 me_ptr) {
  return 1;
}

void VdShutdownEngines_entry() {}

u32 VdGetGraphicsAsicID_entry() {
  return 0x11;
}

u32 VdEnableDisableClockGating_entry([[maybe_unused]] u32 enabled) {
  return 0;
}

/**
 * Sets the graphics interrupt callback. The callback receives r3 of 0 for a normal interrupt,
 * otherwise 1, and r4 of user_data.
 *
 * @param callback The guest address of the callback.
 * @param user_data The value passed to the callback in r4.
 */
void VdSetGraphicsInterruptCallback_entry(u32 callback, MappedVoid user_data) {
  kernel::GetCurrentState().GetFunctionDispatcher()->SetGraphicsInterrupt(
      callback, user_data.GetGuestAddress());
}

/**
 * Initializes the GPU ring buffer, which is memory from MmAllocatePhysicalMemory with
 * kXPageWriteCombine.
 *
 * @param ptr The physical address of the buffer from MmGetPhysicalAddress.
 * @param size_log2 The log2 of the buffer size.
 */
void VdInitializeRingBuffer_entry(MappedVoid ptr, i32 size_log2) {
  kernel::GetCurrentState().InitializeGPURingBuffer(ptr.GetGuestAddress(), size_log2);
}

/**
 * Enables the read pointer write back of the ring buffer.
 *
 * @param ptr The write back location.
 * @param block_size_log2 The log2 of the block size, usually 6 and at most 19.
 */
void VdEnableRingBufferRPtrWriteBack_entry(MappedVoid ptr, i32 block_size_log2) {
  kernel::GetCurrentState().EnableGPUReadPointerWriteBack(ptr.GetGuestAddress(), block_size_log2);
}

void VdGetSystemCommandBuffer_entry(MappedVoid p0_ptr, MappedVoid p1_ptr) {
  p0_ptr.Zero(0x94);
  memory::store<be_u32>(p0_ptr, 0xBEEF0000);
  memory::store<be_u32>(p1_ptr, 0xBEEF0001);
}

void VdSetSystemCommandBufferGpuIdentifierAddress_entry([[maybe_unused]] MappedVoid unk) {}

/**
 * Fills dest_ptr with a packet for the rectangles, then with NOP packets. The title submits them
 * after the swap.
 *
 * @param scaler_source_xy The source position, packed as (x << 16) | y.
 * @param scaler_source_wh The source size, packed as (w << 16) | h.
 * @param scaled_output_xy The output position, packed as (x << 16) | y.
 * @param scaled_output_wh The output size, packed as (w << 16) | h.
 * @param front_buffer_wh The front buffer size, packed as (w << 16) | h.
 * @param vertical_filter_params The vertical filter parameters.
 * @param horizontal_filter_params The horizontal filter parameters.
 * @param unk9 Unused.
 * @param dest_ptr Receives the packets.
 * @param dest_count The number of words to write.
 * @return The number of words written.
 */
u32 VdInitializeScalerCommandBuffer_entry(
    u32 scaler_source_xy, u32 scaler_source_wh, [[maybe_unused]] u32 scaled_output_xy,
    u32 scaled_output_wh, [[maybe_unused]] u32 front_buffer_wh,
    [[maybe_unused]] u32 vertical_filter_type,
    [[maybe_unused]] GuestPtrT<X_D3DFILTER_PARAMETERS> vertical_filter_params,
    [[maybe_unused]] u32 horizontal_filter_type,
    [[maybe_unused]] GuestPtrT<X_D3DFILTER_PARAMETERS> horizontal_filter_params,
    [[maybe_unused]] MappedVoid unk9, MappedVoid dest_ptr, u32 dest_count) {
  auto dest = dest_ptr.AsArray<u32>();
  u32 offset = 0;
  if (dest_count >= 5) {
    dest[offset++] = xenos::BuildPacketType3(xenos::PM4_XE_SET_SCALER, 4);
    dest[offset++] = rex::xenos::kScalerSignature;
    dest[offset++] = scaler_source_xy;
    dest[offset++] = scaler_source_wh;
    dest[offset++] = scaled_output_wh;
  }
  for (u32 i = offset; i < dest_count; ++i) {
    dest[i] = xenos::BuildPacketType2();
  }
  return dest_count;
}

struct BufferScaling {
  be_u16 fb_width;
  be_u16 fb_height;
  be_u16 bb_width;
  be_u16 bb_height;
};

u32 VdCallGraphicsNotificationRoutines_entry(u32 unk0,
                                             [[maybe_unused]] GuestPtrT<BufferScaling> args_ptr) {
  REX_ASSERT(unk0 == 1);

  return 0;
}

u32 VdIsHSIOTrainingSucceeded_entry() {
  return 1;
}

/**
 * Allocates a block that the guest passes to MmFreePhysicalMemory(1, *unk1_ptr).
 *
 * @param unk0 Unused.
 * @param unk1_ptr Receives the block address.
 * @return Always 1.
 */
u32 VdPersistDisplay_entry([[maybe_unused]] u32 unk0, MappedU32 unk1_ptr) {
  if (unk1_ptr) {
    auto heap = kernel::GetCurrentState().GetAddressSpace()->LookupHeapByType(true, 16 * 1024);
    u32 unk1_value;
    heap->Alloc(64, 32, kernel::kMemoryAllocationReserve | kernel::kMemoryAllocationCommit,
                kernel::kMemoryProtectNoAccess, false, &unk1_value);
    *unk1_ptr = unk1_value;
  }

  return 1;
}

u32 VdRetrainEDRAMWorker_entry([[maybe_unused]] u32 unk0) {
  return 0;
}

u32 VdRetrainEDRAM_entry([[maybe_unused]] u32 unk0, [[maybe_unused]] u32 unk1,
                         [[maybe_unused]] u32 unk2, [[maybe_unused]] u32 unk3,
                         [[maybe_unused]] u32 unk4, [[maybe_unused]] u32 unk5) {
  return 0;
}

/**
 * Writes the swap packets into the primary ring buffer. The caller reserves 64 words (256 bytes)
 * there, which are zeroed, filled with the fetch constant write and padded with NOP packets.
 *
 * The fetch constant from the Direct3D 9 texture header holds a virtual address, which is
 * translated to the physical address the GPU works with.
 *
 * @param buffer_ptr The pointer into the primary ring buffer.
 * @param fetch_ptr The front buffer Direct3D 9 texture header fetch.
 * @param unk2 The system writeback pointer.
 * @param unk3 The buffer from VdGetSystemCommandBuffer.
 * @param unk4 The value from VdGetSystemCommandBuffer (0xBEEF0001).
 * @param frontbuffer_ptr The pointer to the front buffer address.
 * @param texture_format_ptr The texture format, k_8_8_8_8 or k_2_10_10_10_AS_16_16_16_16.
 * @param color_space_ptr The xenos::FrontBufferColorSpace.
 * @param width The front buffer width.
 * @param height The front buffer height.
 */
void VdSwap_entry(MappedVoid buffer_ptr, MappedVoid fetch_ptr, [[maybe_unused]] MappedVoid unk2,
                  [[maybe_unused]] MappedVoid unk3, [[maybe_unused]] MappedVoid unk4,
                  MappedU32 frontbuffer_ptr, MappedU32 texture_format_ptr,
                  MappedU32 color_space_ptr, MappedU32 width, MappedU32 height) {
  assert(buffer_ptr);
  assert(fetch_ptr);
  assert(frontbuffer_ptr);
  assert(texture_format_ptr);
  assert(width);
  assert(height);

  xenos::TextureFetch gpu_fetch;
  memory::copy_and_swap_32_unaligned(&gpu_fetch, reinterpret_cast<u32*>(fetch_ptr.GetHostPtr()), 6);

  u32 frontbuffer_virtual_address = gpu_fetch.base_address << 12;
  REX_ASSERT(*frontbuffer_ptr == frontbuffer_virtual_address);
  u32 frontbuffer_physical_address =
      kernel::GetCurrentState().GetAddressSpace()->GetPhysicalAddress(frontbuffer_virtual_address);
  REX_ASSERT(frontbuffer_physical_address != UINT32_MAX);
  if (frontbuffer_physical_address == UINT32_MAX) {
    REXKRNL_ERROR("VdSwap: Invalid front buffer virtual address 0x{:08X}",
                  frontbuffer_virtual_address);
    return;
  }
  gpu_fetch.base_address = frontbuffer_physical_address >> 12;

  auto texture_format = static_cast<rex::xenos::TextureFormat>(texture_format_ptr.GetValue());
  const auto color_space =
      static_cast<rex::xenos::FrontBufferColorSpace>(color_space_ptr.GetValue());
  REX_ASSERT(texture_format == rex::xenos::TextureFormat::k_8_8_8_8 ||
             texture_format == rex::xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16);
  REX_ASSERT(color_space <= rex::xenos::FrontBufferColorSpace::kYCbCr709);
  REX_ASSERT(*width == 1 + gpu_fetch.size_2d.width);
  REX_ASSERT(*height == 1 + gpu_fetch.size_2d.height);

  buffer_ptr.Zero(size_t{64} * 4);

  u32 offset = 0;
  auto dwords = buffer_ptr.AsArray<u32>();

  dwords[offset++] = xenos::BuildPacketType0(
      std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0), 6);
  dwords[offset++] = gpu_fetch.dword_0;
  dwords[offset++] = gpu_fetch.dword_1;
  dwords[offset++] = gpu_fetch.dword_2;
  dwords[offset++] = gpu_fetch.dword_3;
  dwords[offset++] = gpu_fetch.dword_4;
  dwords[offset++] = gpu_fetch.dword_5;

  dwords[offset++] = xenos::BuildPacketType3(xenos::PM4_XE_SWAP, 5);
  dwords[offset++] = rex::xenos::kSwapSignature;
  dwords[offset++] = frontbuffer_physical_address;

  dwords[offset++] = *width;
  dwords[offset++] = *height;
  dwords[offset++] = std::to_underlying(color_space);

  for (u32 i = offset; i < 64; i++) {
    dwords[i] = xenos::BuildPacketType2();
  }
}

void RegisterVideoExports(ModuleObject& module, TitleRuntime& runtime) {
  auto memory = StateOf(runtime).GetAddressSpace();

  // Titles only write the global D3D device pointer.
  u32 p_vd_global_device = memory->SystemHeapAlloc(4, 32, kernel::kSystemHeapPhysical);
  module.SetVariable(0x01BE, p_vd_global_device);
  *memory->TranslateVirtual<be_u32*>(p_vd_global_device) = 0;

  // No XAM D3D device exists, so the pointer stays 0.
  u32 p_vd_global_xam_device = memory->SystemHeapAlloc(4, 32, kernel::kSystemHeapPhysical);
  module.SetVariable(0x01BF, p_vd_global_xam_device);
  *memory->TranslateVirtual<be_u32*>(p_vd_global_xam_device) = 0;

  // The Xenos clock is 500 MHz.
  u32 p_vd_gpu_clock_in_mhz = memory->SystemHeapAlloc(4, 32, kernel::kSystemHeapPhysical);
  module.SetVariable(0x01C0, p_vd_gpu_clock_in_mhz);
  *memory->TranslateVirtual<be_u32*>(p_vd_gpu_clock_in_mhz) = 500;

  u32 p_vd_hsio_calibration_lock = memory->SystemHeapAlloc(28, 32, kernel::kSystemHeapPhysical);
  module.SetVariable(0x01C1, p_vd_hsio_calibration_lock);
  auto hsio_lock = memory->TranslateVirtual<X_RTL_CRITICAL_SECTION*>(p_vd_hsio_calibration_lock);
  RtlInitializeCriticalSectionAndSpinCount(hsio_lock, 10000);
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__VdGetCurrentDisplayGamma, rex::kernel::xboxkrnl::VdGetCurrentDisplayGamma_entry)
REX_EXPORT(__imp__VdGetCurrentDisplayInformation,
           rex::kernel::xboxkrnl::VdGetCurrentDisplayInformation_entry)
REX_EXPORT(__imp__VdQueryVideoMode, rex::kernel::xboxkrnl::VdQueryVideoMode_entry)
REX_EXPORT(__imp__VdQueryVideoFlags, rex::kernel::xboxkrnl::VdQueryVideoFlags_entry)
REX_EXPORT(__imp__VdSetDisplayMode, rex::kernel::xboxkrnl::VdSetDisplayMode_entry)
REX_EXPORT(__imp__VdSetDisplayModeOverride, rex::kernel::xboxkrnl::VdSetDisplayModeOverride_entry)
REX_EXPORT(__imp__VdInitializeEngines, rex::kernel::xboxkrnl::VdInitializeEngines_entry)
REX_EXPORT(__imp__VdShutdownEngines, rex::kernel::xboxkrnl::VdShutdownEngines_entry)
REX_EXPORT(__imp__VdGetGraphicsAsicID, rex::kernel::xboxkrnl::VdGetGraphicsAsicID_entry)
REX_EXPORT(__imp__VdEnableDisableClockGating,
           rex::kernel::xboxkrnl::VdEnableDisableClockGating_entry)
REX_EXPORT(__imp__VdSetGraphicsInterruptCallback,
           rex::kernel::xboxkrnl::VdSetGraphicsInterruptCallback_entry)
REX_EXPORT(__imp__VdInitializeRingBuffer, rex::kernel::xboxkrnl::VdInitializeRingBuffer_entry)
REX_EXPORT(__imp__VdEnableRingBufferRPtrWriteBack,
           rex::kernel::xboxkrnl::VdEnableRingBufferRPtrWriteBack_entry)
REX_EXPORT(__imp__VdGetSystemCommandBuffer, rex::kernel::xboxkrnl::VdGetSystemCommandBuffer_entry)
REX_EXPORT(__imp__VdSetSystemCommandBufferGpuIdentifierAddress,
           rex::kernel::xboxkrnl::VdSetSystemCommandBufferGpuIdentifierAddress_entry)
REX_EXPORT(__imp__VdInitializeScalerCommandBuffer,
           rex::kernel::xboxkrnl::VdInitializeScalerCommandBuffer_entry)
REX_EXPORT(__imp__VdCallGraphicsNotificationRoutines,
           rex::kernel::xboxkrnl::VdCallGraphicsNotificationRoutines_entry)
REX_EXPORT(__imp__VdIsHSIOTrainingSucceeded, rex::kernel::xboxkrnl::VdIsHSIOTrainingSucceeded_entry)
REX_EXPORT(__imp__VdPersistDisplay, rex::kernel::xboxkrnl::VdPersistDisplay_entry)
REX_EXPORT(__imp__VdRetrainEDRAMWorker, rex::kernel::xboxkrnl::VdRetrainEDRAMWorker_entry)
REX_EXPORT(__imp__VdRetrainEDRAM, rex::kernel::xboxkrnl::VdRetrainEDRAM_entry)
REX_EXPORT(__imp__VdSwap, rex::kernel::xboxkrnl::VdSwap_entry)
