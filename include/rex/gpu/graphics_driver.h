/**
 * @file        gpu/graphics_driver.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <tuple>

#include <rex/module.h>
#include <rex/platform/native_window.h>
#include <rex/overlay_renderer.h>
#include <rex/guest.h>
#include <rex/memory/host.h>
#include <rex/result.h>
#include <rex/title.h>
#include <rex/types.h>

namespace rex::kernel::xd3d {
class Device;
}  // namespace rex::kernel::xd3d

namespace rex::gpu {

/** The memory tag of graphics emulation, named "GPU". */
inline constexpr memory::Tag kGPUMemoryTag{3};

struct FrameStatus {
  bool new_frame = false; /**< A finished frame of the title waits for its present. */
  /**
   * The driver applied gpu.frame_limit to the title before this frame. The present thread then
   * presents without a wait for the limit.
   */
  bool title_paced = false;
};

class IXenosGraphicsDriver;

/**
 * A GPU that presents to the window. GraphicsSystem makes the present calls on its present thread.
 * A present is WaitForFrame, BeginPresent, the overlays through IOverlayRenderer, then EndPresent.
 */
class IGraphicsDriver : public IInterface, public IOverlayRenderer {
 public:
  static constexpr InterfaceType kInterface{::rex::detail::kTypeName<IGraphicsDriver>, 4};
  REX_MODULE_PREFIX(modules::kGraphics)

  /**
   * Returns what the window needs to have for this driver, called before the window opens.
   *
   * @return True when the driver presents through a Vulkan surface.
   */
  virtual bool RequiresVulkanSurface() const { return false; }

  /**
   * Casts to the Xenos driver. Works across a module boundary where dynamic_cast does not.
   *
   * @return The Xenos driver, or nullptr for a native driver.
   */
  virtual IXenosGraphicsDriver* AsXenos() { return nullptr; }

  /**
   * Returns the XD3D device of a driver that draws from the Direct3D calls of the title. The
   * runtime uses it for the shims of the group xd3d. The driver holds the object.
   *
   * @return The device, or nullptr for a driver that draws from the commands of the GPU.
   */
  virtual kernel::xd3d::Device* GetXD3DDevice() { return nullptr; }

  /**
   * Reports whether the host graphics device is lost. Any thread.
   *
   * @return True from the loss of the device until the driver creates a new one. The default is
   *         false.
   */
  virtual bool IsDeviceLost() const { return false; }

  /**
   * Gives the driver the window to present to. Called after Initialize, before AttachTitle and the
   * first present, only when the app has a window. Called again on the present thread when the
   * native window changes, as when an Android app returns from the background. A window of type
   * kNone has no surface, and BeginPresent returns false until a window with a surface arrives.
   * Also called with a window of type kNone when the driver detaches, and the driver then holds
   * nothing of the window. That call comes on the thread that detaches the driver, after the last
   * present.
   *
   * @return Ok, or the failure of the provider or presenter, which stops the graphics start.
   */
  [[nodiscard]] virtual Result<void> SetSurface(const NativeWindow& window) {
    (void)window;
    return {};
  }

  /**
   * Called when a title launches, and when the driver attaches while a title is loaded. The driver
   * takes what it uses from the title here. It can be called again after DetachTitle. After an
   * error the system calls DetachTitle. No title thread is in a graphics call when the driver
   * attaches to a loaded title.
   *
   * @return Ok, or an error that stops the launch or the attach.
   */
  [[nodiscard]] virtual Result<void> AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                                 IPhysicalWriteWatch& watch,
                                                 IGuestInterrupts& interrupts) {
    (void)info;
    (void)memory;
    (void)watch;
    (void)interrupts;
    return {};
  }

  /**
   * Called when the title stops and when the driver detaches from a loaded title. On return the
   * driver holds no memory spans, listeners, threads or guards from AttachTitle. It can be called
   * more than once. A driver that guest threads call through hooks refuses new calls and waits
   * for the running ones before it returns.
   */
  virtual void DetachTitle() {}

  /**
   * Called at each guest vertical blank from AttachTitle to DetachTitle, on the vblank thread. The
   * default raises the graphics interrupt of the vertical blank.
   *
   * @param interrupts Runs title code on the calling thread.
   */
  virtual void OnVBlank(IGuestInterrupts& interrupts) {
    std::ignore = interrupts.RaiseGraphicsInterrupt(0, 2);
  }

  /** Waits until the title finishes a frame or the time runs out. */
  virtual FrameStatus WaitForFrame(u32 timeout_ms) = 0;

  /**
   * Resizes the swap chain. Called before BeginPresent after the window changed size. Both sizes
   * are 0 while the window is minimized.
   */
  virtual void ResizeSurface(u32 width, u32 height) = 0;

  /**
   * Starts a present by drawing the next title frame, scaled to the window, into the next swap
   * chain image. Without a new frame it draws the last one again.
   *
   * @return True when there is an image to draw to, false while minimized or the surface is lost,
   *         and the present is skipped.
   */
  [[nodiscard]] virtual bool BeginPresent() = 0;

  /** Finishes the present started by a BeginPresent that returned true. */
  virtual void EndPresent() = 0;
};

}  // namespace rex::gpu
