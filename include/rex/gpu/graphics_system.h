/**
 * @file        gpu/graphics_system.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/types.h>

namespace rex::gpu {

struct FrameStats {
  f64 frame_time_ms = 0.0; /**< Average time between title frames over the last second. */
  f64 fps = 0.0;
  u64 frame_count = 0; /**< Title frames since launch. */
};

class GraphicsSettings final : public SettingOwner {
 public:
  GraphicsSettings() : SettingOwner("gpu") {}

  REX_SETTING(
      std::string, driver, "any",
      "Graphics module, which is xenos-d3d12, xenos-vulkan, xenos-null, xd3d or the name of "
      "a module that the program provides. When the value is a list separated by commas, the "
      "program uses the first module that loads. any is xenos-d3d12,xenos-vulkan on "
      "Windows and xenos-vulkan elsewhere. With none, the program loads no graphics module",
      kRequiresRestart);
  REX_SETTING(bool, vsync, true, "Wait for vertical blank when presenting");
  REX_SETTING(f64, frame_limit, 0.0,
              "Most frames per second, 0 for no limit. With the XD3D renderer, the title runs no "
              "faster than this rate. With any other graphics module, only the presents are "
              "limited. A value above 0 and below 1 counts as 1",
              Range{0.0, 1000.0});
  REX_SETTING(f64, vblank_rate, 0.0,
              "Guest vblank rate in Hz. When 0, it is the refresh rate that the title requests, or "
              "else the refresh rate of the video mode",
              Range{0.0, 1000.0});
  REX_SETTING(i32, resolution_scale_x, 1, "Draw resolution scale X", Range{1, 8}, kRequiresRestart);
  REX_SETTING(i32, resolution_scale_y, 1, "Draw resolution scale Y", Range{1, 8}, kRequiresRestart);
  REX_SETTING(i32, anisotropy, 4,
              "Anisotropic filtering level of textures, which is 2, 4, 8 or 16. With 1, textures "
              "have no anisotropic filtering. With 0, the title chooses the level",
              Allowed("0", "1", "2", "4", "8", "16"));
};

/** What a frame event carries. */
struct FrameInfo {
  u64 number = 0; /**< The title frame, counted from 1 for each title launch. */
};

/**
 * The frame event of a module. A running module that serves it receives each title frame while a
 * title is launched. A module that loads during a title receives the frames from then on, and one
 * that unloads can still be in the call on the thread that ends the frame.
 */
REX_DECLARE_INTERFACE(IFrameEvents, 1)
/** Runs in IGraphicsSystem::EndTitleFrame, on the guest thread that ends the frame. */
  virtual void OnTitleFrame(const FrameInfo& frame) = 0;
};

/**
 * Runs the present thread when a driver exists and routes the guest kernel's
 * Vd calls and GPU register accesses to a Xenos driver. With no driver a project that presents
 * itself calls CountTitleFrame and UISystem::DrawOverlays from its own present.
 */
REX_DECLARE_INTERFACE(IGraphicsSystem, 7)
  virtual GraphicsSettings& GetSettings() = 0;

  virtual bool HasDriver() const = 0;

  /** Returns the module name of the selected driver, or none. */
  virtual std::string GetDriverName() const = 0;

  /**
   * Returns whether the graphics driver lost its host graphics device. Any thread while no driver
   * attaches or detaches.
   *
   * @return True when the device of the attached driver is lost, false with no driver.
   */
  virtual bool IsDeviceLost() const = 0;

  /**
   * Counts one title frame, for a project that presents with its own renderer. Any thread.
   */
  virtual void CountTitleFrame() = 0;

  /**
   * Ends one title frame and calls OnTitleFrame of each receiver. VdSwap calls it. A program that
   * ends its frames without VdSwap calls it from its own swap hook. Call on a guest thread of the
   * launched title.
   */
  virtual void EndTitleFrame() = 0;

  /** Returns the frame counters. Any thread. The result is a snapshot. */
  virtual FrameStats GetFrameStats() const = 0;

  /**
   * Returns what the window needs to have for the graphics driver, valid after the PreInit of the
   * graphics module.
   *
   * @return True when the loaded driver presents through a Vulkan surface. With no driver, false on
   *         Windows and true elsewhere.
   */
  virtual bool RequiresVulkanSurface() const = 0;
};

}  // namespace rex::gpu

/**
 * Returns the graphics system of the running app, the pointer
 * REX_INTERFACE(::rex::gpu::IGraphicsSystem) returns.
 *
 * @return The system, or null when the app has none.
 *
 * @code
 * if (rex::gpu::IGraphicsSystem* graphics = REX_GRAPHICS()) {
 *   const rex::gpu::FrameStats stats = graphics->GetFrameStats();
 * }
 * @endcode
 */
#define REX_GRAPHICS() REX_INTERFACE(::rex::gpu::IGraphicsSystem)
