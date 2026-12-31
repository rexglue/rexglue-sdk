/**
 * @file        gpu/graphics_system_impl.h
 * @brief       The calls the title runtime and the app make on the graphics system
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

#include <rex/guest.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/platform/native_window.h>
#include <rex/result.h>
#include <rex/title.h>
#include <rex/types.h>

namespace rex::kernel::xd3d {
class DeviceBase;
}  // namespace rex::kernel::xd3d

namespace rex::gpu {

/**
 * The graphics calls of the title runtime and the app. The kernel attaches and detaches the title
 * and forwards the GPU calls of the guest. The app forwards window changes. A module can serve it.
 * Only the app and the kernel find it.
 */
REX_DECLARE_PRIVATE_INTERFACE(IGraphicsSystemImpl, 4)
/**
 * @return Ok, or the error that stops the launch.
 */
  [[nodiscard]] virtual Result<void> AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                                 IPhysicalWriteWatch& watch,
                                                 IGuestInterrupts& interrupts) = 0;

  virtual void DetachTitle() = 0;

  /**
   * Sets up the command processor ring buffer. The system keeps the values until DetachTitle. A
   * driver that is not Xenos does not receive them, and the system warns once when that driver has
   * no XD3D device.
   *
   * @param address Guest physical address of the ring buffer.
   * @param size_log2 Log2 of the ring buffer size.
   */
  virtual void InitializeRingBuffer(u32 address, u32 size_log2) = 0;

  /**
   * Turns on the read pointer write back. The system keeps the values until DetachTitle. Without a
   * Xenos driver the system writes the read pointer back when the guest writes it.
   *
   * @param address Guest physical address the read pointer is written to.
   * @param block_size_log2 Log2 of the write back block size.
   */
  virtual void EnableReadPointerWriteBack(u32 address, u32 block_size_log2) = 0;

  /**
   * Reads a GPU register for a guest MMIO read.
   *
   * @return The register value, and 0 for a register nothing backs.
   */
  virtual u32 ReadRegister(u32 index) = 0;

  /** Writes a GPU register for a guest MMIO write. */
  virtual void WriteRegister(u32 index, u32 value) = 0;

  /**
   * Notifies the present thread that the window changed size. The driver resizes before the next
   * BeginPresent, and the system keeps the size for a later driver. Both sizes are 0 while the
   * window is minimized.
   */
  virtual void OnSurfaceResized(u32 width, u32 height) = 0;

  /**
   * Notifies the present thread that the native window changed. The driver receives it through
   * SetSurface before the next BeginPresent, and the system keeps it for a later driver.
   *
   * @param window The new window, of type kNone while the window has no surface.
   */
  virtual void OnNativeWindowChanged(const NativeWindow& window) = 0;

  /**
   * Sets the function that runs posted UI work while the system waits for the present thread to
   * end.
   *
   * @param serve Waits up to the given time for UI work, runs it, and returns false once the UI
   *        has ended. An empty function serves nothing.
   */
  virtual void SetTaskRunner(MoveOnlyFunction<bool(std::chrono::milliseconds)> serve) = 0;

  /** Returns the XD3D device of the driver, null without a driver or when it has none. */
  virtual kernel::xd3d::DeviceBase* GetXD3DDevice() = 0;

  /**
   * Sets the refresh rate the title asked for. The system keeps it until DetachTitle.
   *
   * @param hz The rate, 0 for the refresh rate of the video mode.
   */
  virtual void SetRefreshRate(u32 hz) = 0;
};

}  // namespace rex::gpu
