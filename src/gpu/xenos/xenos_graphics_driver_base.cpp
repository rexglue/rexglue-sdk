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

#include "gpu/xenos/xenos_graphics_driver_base.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>

#include <rex/string/text.h>
#include "gpu/xenos/command_processor.h"
#include <rex/assert.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/path_settings.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/immediate_drawer.h"
#include "gpu/xenos/host/presenter.h"

namespace {

rex::gpu::CommandProcessor::SwapPostEffect ParseSwapPostEffect(const std::string& effect_name) {
  std::string lowered = rex::string::utf8_lower_ascii(effect_name);
  std::ranges::replace(lowered, '-', '_');
  if (lowered == "fxaa") {
    return rex::gpu::CommandProcessor::SwapPostEffect::kFXAA;
  }
  if (lowered == "fxaa_extreme" || lowered == "extreme") {
    return rex::gpu::CommandProcessor::SwapPostEffect::kFXAAExtreme;
  }
  return rex::gpu::CommandProcessor::SwapPostEffect::kNone;
}
}  // namespace

namespace rex::gpu {

XenosGraphicsDriverBase::XenosGraphicsDriverBase() = default;

XenosGraphicsDriverBase::~XenosGraphicsDriverBase() {}

Result<void> XenosGraphicsDriverBase::Connect(ISettingsRegistry& registry,
                                              GraphicsSettings* graphics) {
  if (auto registered = registry.Register(*this); !registered) {
    return Err(ErrorCategory::kConfig,
               std::format("gpu.xenos settings: {}", registered.error().message));
  }
  settings_ = &registry;
  graphics_settings_ = graphics;
  return Ok();
}

void XenosGraphicsDriverBase::Disconnect() {
  if (settings_ != nullptr) {
    graphics_settings_ = nullptr;
    settings_->Unregister(*this);
    settings_ = nullptr;
  }
}

Result<void> XenosGraphicsDriverBase::Init(bool with_presentation) {
  REX_TRY_VOID(CreateProvider(with_presentation));
  device_lost_.store(false, std::memory_order_release);
  with_presentation_ = with_presentation;
  return Ok();
}

Result<void> XenosGraphicsDriverBase::SetSurface(const NativeWindow& window) {
  if (presentation_) {
    presentation_->SetWindow(window);
    return Ok();
  }
  if (!provider_ || !with_presentation_) {
    return Err(ErrorCategory::kRuntime, "the graphics driver has no device that presents");
  }
  presentation_ = XenosPresentation::Create(
      window, *provider_, *this,
      [this](bool is_responsible, [[maybe_unused]] bool statically_from_ui_thread) {
        OnHostGPULossFromAnyThread(is_responsible);
      });
  if (!presentation_) {
    return Err(ErrorCategory::kRuntime, "Unable to create presenter");
  }
  return Ok();
}

void XenosGraphicsDriverBase::ResizeSurface(u32 width, u32 height) {
  if (presentation_ && !IsDeviceLost()) {
    presentation_->Resize(width, height);
  }
}

bool XenosGraphicsDriverBase::BeginPresent() {
  return !IsDeviceLost() && presentation_ && presentation_->ConnectToWindow();
}

void XenosGraphicsDriverBase::RenderOverlays(ImDrawData& draw_data) {
  if (presentation_) {
    presentation_->SetOverlays(draw_data);
  }
}

void XenosGraphicsDriverBase::EndPresent() {
  if (presentation_) {
    presentation_->Present();
  }
}

bool XenosGraphicsDriverBase::IsVSyncEnabled() const {
  return graphics_settings_ != nullptr ? graphics_settings_->vsync.Get() : true;
}

u32 XenosGraphicsDriverBase::GetResolutionScaleX() const {
  return static_cast<u32>(std::max<i32>(
      1, graphics_settings_ != nullptr ? graphics_settings_->resolution_scale_x.Get() : 1));
}

u32 XenosGraphicsDriverBase::GetResolutionScaleY() const {
  return static_cast<u32>(std::max<i32>(
      1, graphics_settings_ != nullptr ? graphics_settings_->resolution_scale_y.Get() : 1));
}

i32 XenosGraphicsDriverBase::GetAnisotropicOverride() const {
  return graphics_settings_ != nullptr ? graphics_settings_->anisotropic_override.Get() : 3;
}

Result<void> XenosGraphicsDriverBase::AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                                  IPhysicalWriteWatch& watch,
                                                  IGuestInterrupts& interrupts) {
  if (settings_ == nullptr) {
    return Err(ErrorCategory::kRuntime, "AttachTitle needs Connect first");
  }
  if (IsDeviceLost()) {
    return Err(ErrorCategory::kRuntime, "the graphics device was lost. Restart the program");
  }
  title_info_ = info;
  physical_memory_ = &memory;
  write_watch_ = &watch;
  guest_interrupts_ = &interrupts;

  command_processor_ = CreateCommandProcessor();
  if (!command_processor_->Initialize()) {
    REXGPU_ERROR("Unable to initialize command processor");
    return Err(ErrorCategory::kRuntime, "Unable to initialize command processor");
  }
  command_processor_->SetDesiredSwapPostEffect(ParseSwapPostEffect(swap_post_effect.Get()));

  if (const std::filesystem::path cache_root = REX_PATHS().cache_root.Get(); !cache_root.empty()) {
    REX_TRY_VOID(InitializeShaderStorage(cache_root, title_info_.title_id, false));
  }

  return Ok();
}

void XenosGraphicsDriverBase::DetachTitle() {
  if (command_processor_) {
    command_processor_->Shutdown();
    command_processor_.reset();
  }
  shader_storage_opened_ = false;
  physical_memory_ = nullptr;
  write_watch_ = nullptr;
  guest_interrupts_ = nullptr;
}

void XenosGraphicsDriverBase::Shutdown() {
  DetachTitle();

  presentation_.reset();
  provider_.reset();
}

void XenosGraphicsDriverBase::OnHostGPULossFromAnyThread(bool is_responsible) {
  if (device_lost_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  REXGPU_ERROR("The graphics device was lost{}. Rendering stops",
               is_responsible ? ", probably due to an internal error" : "");
}

u32 XenosGraphicsDriverBase::ReadRegister(u32 r) {
  if (physical_memory_ == nullptr) {
    return 0;
  }

  if (const auto fixed = xenos::ReadFixedRegister(r, title_info_.video_mode)) {
    return *fixed;
  }

  if (!register_file_.GetRegisterInfo(r)) {
    REXGPU_WARN_ONCE(unknown_read_once_, r, "GPU: Read from unknown register ({:04X})", r);
  }

  REX_ASSERT(r < xenos::RegisterFile::kRegisterCount);
  return register_file_.values[r];
}

void XenosGraphicsDriverBase::WriteRegister(u32 r, u32 value) {
  switch (r) {
    case static_cast<u32>(xenos::Register::CP_RB_WPTR):
      if (command_processor_) {
        command_processor_->UpdateWritePointer(value);
      }
      break;
    case static_cast<u32>(xenos::Register::D1GRPH_PRIMARY_SURFACE_ADDRESS):
      break;
    default:
      REXGPU_WARN_ONCE(unknown_write_once_, r, "Unknown GPU register {:04X} write: {:08X}", r,
                       value);
      break;
  }

  REX_ASSERT(r < xenos::RegisterFile::kRegisterCount);
  register_file_.values[r] = value;
}

void XenosGraphicsDriverBase::InitializeRingBuffer(u32 ptr, u32 size_log2) {
  command_processor_->InitializeRingBuffer(ptr, size_log2);
}

void XenosGraphicsDriverBase::EnableReadPointerWriteBack(u32 ptr, u32 block_size_log2) {
  command_processor_->EnableReadPointerWriteBack(ptr, block_size_log2);
}

FrameStatus XenosGraphicsDriverBase::WaitForFrame(u32 timeout_ms) {
  std::unique_lock lock(frame_mutex_);
  frame_signal_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [this] { return swap_count_ != swap_seen_; });
  FrameStatus status;
  status.new_frame = swap_count_ != swap_seen_;
  swap_seen_ = swap_count_;
  return status;
}

void XenosGraphicsDriverBase::NotifySwap() {
  {
    std::lock_guard lock(frame_mutex_);
    ++swap_count_;
  }
  log::AdvanceFrameNumber();
  frame_signal_.notify_all();
}

void XenosGraphicsDriverBase::DispatchInterruptCallback(u32 source, u32 cpu) {
  if (auto raised = guest_interrupts_->RaiseGraphicsInterrupt(source, cpu); !raised) {
    REXGPU_ERROR("Graphics interrupt refused, {}", raised.error().message);
  }
}

void XenosGraphicsDriverBase::ClearCaches() {
  command_processor_->CallInThread([&]() { command_processor_->ClearCaches(); });
}

void XenosGraphicsDriverBase::InvalidateGPUMemory() {
  command_processor_->CallInThread([&]() { command_processor_->InvalidateGPUMemory(); });
}

Result<void> XenosGraphicsDriverBase::InitializeShaderStorage(const std::filesystem::path& root,
                                                              u32 title_id, bool blocking) {
  if (!store_shaders.Get() || shader_storage_opened_ || !command_processor_) {
    return Ok();
  }
  shader_storage_opened_ = true;
  if (blocking) {
    command_processor_->CallInThreadAndWait([this, root = std::filesystem::path(root), title_id]() {
      command_processor_->InitializeShaderStorage(root, title_id, true);
    });
  } else {
    command_processor_->CallInThread([this, root = std::filesystem::path(root), title_id]() {
      command_processor_->InitializeShaderStorage(root, title_id, false);
    });
  }
  return Ok();
}

}  // namespace rex::gpu
