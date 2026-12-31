/**
 * @file        ui/ui_state.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <thread>
#include <vector>

#include <rex/input_keys.h>
#include <rex/logging/logger.h>
#include <rex/platform/native_window.h>
#include <rex/title.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/window.h>
#include <rex/utility.h>
#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/ui/style.h>
#include "ui/ui_system.h"

#include "ui/imgui_host.h"
#include "ui/overlay/achievement_toast.h"
#include "ui/overlay/console/model.h"
#include "ui/overlay/console_command_table.h"
#include "ui/overlay/console_host.h"
#include "ui/overlay/bind_table.h"
#include "ui/overlay/overlay_context.h"
#include "ui/overlay/overlay_registry.h"

namespace rex::apu {
class IAudioSystem;
}  // namespace rex::apu

namespace rex::gpu {
class IGraphicsSystem;
}  // namespace rex::gpu

namespace rex::hid {
class IInputSystem;
}  // namespace rex::hid

namespace rex::ui {

/** A function posted to the UI thread by a caller that waits for it. */
struct SyncWait {
  std::mutex mutex;
  std::condition_variable done_cv;
  bool running = false;
  bool done = false;
  /** Set when the caller stops waiting. The posted function then does not run. */
  bool cancelled = false;
  MoveOnlyFunction<void()> fn;
};

struct UISystem::State {
  explicit State(UISystem& owner_system);
  ~State();

  struct Dispatcher final : rex::ui::IUIEventListener {
    explicit Dispatcher(State& owner_state) : state(owner_state) {}
    void OnUIEvent(const ui::UIEvent& event) override;
    void OnInputEvent(InputEvent& event) override;
    State& state;
  };

  UISystem& owner;
  Dispatcher dispatcher{*this};
  rex::ui::IUIDriver* driver = nullptr;
  rex::hid::IInputSystem* input = nullptr;
  rex::apu::IAudioSystem* audio = nullptr;
  rex::gpu::IGraphicsSystem* graphics = nullptr;
  MoveOnlyFunction<void(u32, u32)> resize_handler;
  MoveOnlyFunction<void(const NativeWindow&)> native_window_changed_handler;
  /** The native window the window handler last received, or the one at the window opening. */
  NativeWindow reported_window;
  std::thread::id ui_thread;

  std::atomic<bool> started{false};
  std::atomic<bool> headless{true};
  std::atomic<bool> window_open{false};
  std::atomic<bool> focused{false};
  std::atomic<bool> stopping{false};
  /** Set while a title unloads. DrawOverlays builds no frame while set. */
  std::atomic<bool> title_unloading{false};
  std::atomic<bool> stopped{false};
  std::atomic<bool> reset_textures{false};
  std::atomic<bool> quit{false};
  std::atomic<u32> dialog_count{0};
  std::atomic<u32> overlay_visible_count{0};

  std::mutex post_mutex;
  std::condition_variable post_wake;
  std::deque<MoveOnlyFunction<void()>> posts;
  u32 sync_calls = 0;
  /** The calls of IUIDriver::WakeUp that run now. Guarded by post_mutex. */
  u32 wake_calls = 0;
  /** The waiting calls that DrawOverlays posted. Guarded by post_mutex. */
  std::vector<std::shared_ptr<SyncWait>> refusable;
  std::condition_variable sync_idle;

  std::mutex listener_mutex;
  std::vector<rex::ui::IUIEventListener*> listeners;
  std::mutex delivery_mutex;

  std::mutex frame_mutex;

  std::unique_ptr<ui::ImGuiHost> imgui;
  ui::Style style;
  ui::Style applied_style;
  MoveOnlyFunction<void()> close_handler;
  ISettingsRegistry* registry = nullptr;
  ILogger* logger = nullptr;
  ui::BindTable binds;
  std::unique_ptr<ui::OverlayRegistry> overlays;
  ScopeGuard standard_overlays;
  std::unique_ptr<ui::ModuleOverlayContext> overlay_context;
  std::unique_ptr<log::LogCaptureSink> log_capture;
  ScopeGuard log_capture_guard;
  ScopeGuard pointer_guard;
  std::unique_ptr<ui::ConsoleModel> console;
  std::unique_ptr<ui::ConsoleCommandTable> console_commands;
  std::unique_ptr<ui::ConsoleDockHost> console_host;
  ui::FrameStatsProvider frame_stats;
  TitleInfo title_info;
  IAchievementRegistry* achievements = nullptr;
  u32 prompt_count = 0;
  std::mutex toast_mutex;
  std::unique_ptr<ui::AchievementToastDialog> toast;
  ScopeGuard toast_listener;

  u32 window_width = 0;
  u32 window_height = 0;
  bool minimized = false;
  f32 content_scale = 1.0f;
  PointerMode applied_pointer_mode = PointerMode::kFree;
  bool cursor_hidden_by_timeout = false;
  bool block_acquired = false;
  std::atomic<bool> block_held{false};
  std::chrono::steady_clock::time_point last_pointer_motion;
  std::vector<ScopeGuard> watches;

  /** The fullscreen state last passed to the driver. */
  struct AppliedFullscreen {
    bool fullscreen = false;
    bool exclusive = false;
    i32 monitor = 0;
    u32 mode_width = 0;
    u32 mode_height = 0;

    bool operator==(const AppliedFullscreen&) const = default;
  };

  /** The window limits last passed to the driver. */
  struct AppliedLimits {
    u32 min_width = 0;
    u32 min_height = 0;
    ui::AspectRatio ratio = ui::AspectRatio::kStretch;

    bool operator==(const AppliedLimits&) const = default;
  };

  std::optional<AppliedFullscreen> applied_fullscreen;
  std::optional<std::pair<u32, u32>> applied_size;
  std::optional<AppliedLimits> applied_limits;
  std::optional<std::string> applied_title;
  std::string default_title;

  AppliedFullscreen ResolveFullscreen() const;
  AppliedLimits ResolveLimits() const;
  std::optional<std::pair<u32, u32>> ResolveSize() const;
  void ApplySize(std::pair<u32, u32> size);

  bool IsUIThread() const { return std::this_thread::get_id() == ui_thread; }
  void ExecutePosts();
  void WakeLoop();

  void OpenWindow();
  void CloseWindow();
  void WatchWindowSettings();
  void RequestClose();
  /** Calls the window handler when the driver reports a native window other than the last one. */
  void ReportNativeWindow();
  void OnEvent(ui::UIEvent& event);
  void OnInputEvent(InputEvent& event);
  void RefreshCapture();
  bool IsCaptureActive() const;
  bool IsOverlayCapturingInput(bool keyboard) const;
  bool IsHeldByOverlay(const InputEvent& event) const;
  void ApplyPointerMode(PointerMode mode);
  void UpdateCursorHideDelay();
  void SyncOverlayBlock();
  void DestroyPrompts() const;
  void CreateImGui();
  void CreateToast();
  void ReleaseToast();
};

}  // namespace rex::ui
