/**
 * @file        gpu/graphics_state.h
 * @brief       Private state of GraphicsSystem
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <deque>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>

#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include "gpu/graphics_system.h"
#include <rex/guest.h>
#include <rex/platform/native_window.h>
#include <rex/ppc/mmio.h>
#include <rex/title.h>
#include <rex/utility.h>

namespace rex::gpu {

struct GraphicsSystem::State {
  explicit State(GraphicsSystem& owner_system) : owner(owner_system) {}

  void CountFrame();

  /** Takes the receivers of the frame event at the interface generation given. */
  void CollectFrameEvents(u64 generation);

  void PresentLoop(const std::stop_token& stop);

  void VblankLoop(const std::stop_token& stop);

  /** Warns once that a Vd call arrived with no Xenos driver. */
  void WarnNoXenos(const char* what);

  u32 ReadNullRegister(u32 index);

  void WriteNullRegister(u32 index, u32 value);

  void ReleaseWindow();

  void ClearTitle();

  /** Gives the driver the stored title and starts the vblank thread. */
  [[nodiscard]] Result<void> AttachTitleToDriver();

  GraphicsSystem& owner;
  rex::gpu::IGraphicsDriver* driver = nullptr;
  const rex::gpu::IGraphicsDriver* loaded_driver = nullptr;
  std::string loaded_name;
  IInterfaceFactory* frame_event_source = nullptr;
  /** Written only while no guest thread runs, and by the thread that ends title frames. */
  std::vector<rex::gpu::IFrameEvents*> frame_events;
  /** The interface generation frame_events holds the receivers of, empty with no title. */
  std::optional<u64> frame_generation;
  std::atomic<u64> title_frames{0};
  /** The refresh rate the title asked for, 0 for the rate of the video mode. */
  std::atomic<u32> refresh_rate{0};
  /** True when the title launched with the XD3D device of a driver. */
  bool title_uses_driver_device = false;
  MoveOnlyFunction<bool(std::chrono::milliseconds)> serve_ui;
  rex::gpu::IXenosGraphicsDriver* xenos = nullptr;
  std::jthread present_thread;
  std::atomic<bool> present_finished{false};

  mutable std::mutex stats_mutex;
  std::deque<std::chrono::steady_clock::time_point> frame_times;
  u64 frame_count = 0;

  std::mutex hook_mutex;
  MoveOnlyFunction<void(IOverlayRenderer&)> overlay_hook;
  MoveOnlyFunction<void()> overlay_reset;

  std::mutex resize_mutex;
  bool resize_pending = false;
  bool has_size = false;
  u32 width = 0;
  u32 height = 0;
  std::optional<NativeWindow> window;
  bool window_changed = false;
  bool window_given = false;

  TitleInfo title_info;
  IPhysicalMemory* memory = nullptr;
  IPhysicalWriteWatch* watch = nullptr;
  IGuestInterrupts* interrupts = nullptr;
  ScopeGuard vblank_thread;
  /** The address and size log2 of the ring buffer. */
  std::optional<std::pair<u32, u32>> ring_buffer;
  u32 writeback_block_log2 = 0;
  std::atomic<u32> null_writeback{0};
  std::array<std::atomic<u32>, rex::ppc::kMMIOBlockSize / 4> null_registers{};

  std::atomic<bool> warned{false};
  std::atomic<u32> warning_count{0};
};

}  // namespace rex::gpu
