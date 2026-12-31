/**
 * @file        gpu/graphics_system.h
 * @brief       The graphics system the app owns
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <memory>
#include <string>

#include <rex/gpu/graphics_system_impl.h>
#include <rex/overlay_renderer.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/utility.h>

#include <rex/logging/log_category.h>

REXLOG_TABLE(kGraphicsLog, gpu)

namespace rex::gpu {

/** Runs the graphics driver and routes the Vd calls. The graphics module attaches the driver. */
class GraphicsSystem final : public rex::gpu::IGraphicsSystem, public IGraphicsSystemImpl {
 public:
  GraphicsSystem();
  ~GraphicsSystem() override;

  rex::gpu::GraphicsSettings& GetSettings() override { return settings_; }
  bool HasDriver() const override;
  std::string GetDriverName() const override;
  bool IsDeviceLost() const override;
  void CountTitleFrame() override;
  void EndTitleFrame() override;
  rex::gpu::FrameStats GetFrameStats() const override;
  bool RequiresVulkanSurface() const override;

  /**
   * Takes the driver the module loaded, which the queries report before it is attached.
   *
   * @param driver The driver, or null for none.
   * @param name The name it loaded by. Empty for none.
   */
  void SetLoadedDriver(const rex::gpu::IGraphicsDriver* driver, std::string name);

  /**
   * Sets where the receivers of the frame event come from.
   *
   * @param factory The lookup of the modules, or null for none.
   */
  void SetFrameEventSource(IInterfaceFactory* factory);

  [[nodiscard]] Result<void> AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                         IPhysicalWriteWatch& watch,
                                         IGuestInterrupts& interrupts) override;
  void DetachTitle() override;
  void InitializeRingBuffer(u32 address, u32 size_log2) override;
  void EnableReadPointerWriteBack(u32 address, u32 block_size_log2) override;
  u32 ReadRegister(u32 index) override;
  void WriteRegister(u32 index, u32 value) override;
  void OnSurfaceResized(u32 width, u32 height) override;
  void OnNativeWindowChanged(const NativeWindow& window) override;
  void SetTaskRunner(MoveOnlyFunction<bool(std::chrono::milliseconds)> serve) override;
  kernel::xd3d::DeviceBase* GetXD3DDevice() override;
  void SetRefreshRate(u32 hz) override;

  /**
   * Gives a driver the window, then the loaded title and its ring buffer and write back values, and
   * starts the vblank thread and the present thread. An attached driver is detached first. No title
   * thread may be in a graphics call. With a title loaded, the call fails and changes nothing when
   * the new driver has an XD3D device or the title launched with one.
   *
   * @param driver An initialized driver, which must outlive the attachment.
   * @return Success, or the reason the driver cannot run. The system then has no driver, except
   *         after the refusal above, which keeps the attached one.
   */
  [[nodiscard]] Result<void> AttachDriver(rex::gpu::IGraphicsDriver& driver);

  /**
   * Joins the present thread and the vblank thread, detaches the title from the driver, takes the
   * window back from the driver and releases the driver. The system keeps the title values, and the
   * GPU registers come from its own register file. No title thread may be in a graphics call.
   */
  void DetachDriver();

  /**
   * Sets what draws the overlays in each present.
   *
   * @param hook Called on the present thread between BeginPresent and EndPresent.
   * @param reset Called by DetachDriver after the last call of the hook with the driver.
   */
  void SetOverlayHook(MoveOnlyFunction<void(IOverlayRenderer&)> hook,
                      MoveOnlyFunction<void()> reset);

  /** Reports whether the driver is a Xenos driver that receives the Vd calls. */
  bool HasXenos() const;

 private:
  rex::gpu::GraphicsSettings settings_;
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace rex::gpu
