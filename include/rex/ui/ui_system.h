/**
 * @file        ui/ui_system.h
 * @brief       UI system, overlays and dialogs
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 * @remarks     Parts derived from Xenia (Ben Vanik, 2022).
 */

#pragma once

#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/platform.h>
#include <rex/input_keys.h>
#include <rex/module.h>
#include <rex/ui/dialog.h>
#include <rex/platform/locale.h>
#include <rex/platform/native_window.h>
#include <rex/ui/window.h>
#include <rex/ui/ui_event.h>
#include <rex/utility.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/title.h>
#include <rex/types.h>
#include <rex/overlay_renderer.h>

struct ImGuiIO;

namespace rex::ui {

/**
 * A window the UI system draws with ImGui. Add it with IUISystem::AddDialog. Every hook runs on the
 * UI thread. Derive from DialogBase to take the defaults.
 */
class IDialog {
 public:
  virtual ~IDialog() = default;

  /**
   * @param io The IO of the current ImGui context.
   * @return False to close the dialog. The system then calls OnClose once and removes the dialog.
   */
  virtual bool Draw(ImGuiIO& io) = 0;

  /** Called once after Draw returned false, before the system removes the dialog. */
  virtual void OnClose() = 0;

  /**
   * Reports whether the dialog needs a repaint after every frame.
   *
   * @return True when the dialog changes without outside events.
   */
  virtual bool RequiresContinuousPaint() const = 0;

  /**
   * Reports whether the dialog takes all title input while it shows, the pads included.
   *
   * @return True to block the title input.
   */
  virtual bool BlocksTitleInput() const = 0;

  virtual void OnShow() = 0;

  /**
   * Lets an overlay handle its toggle bind while hidden.
   *
   * @return True when the dialog handled the toggle and stays hidden.
   */
  virtual bool OnToggle() = 0;
};

/** An IDialog with default hooks. Draw stays pure. */
class DialogBase : public IDialog {
 public:
  void OnClose() override {}

  bool RequiresContinuousPaint() const override { return true; }

  bool BlocksTitleInput() const override { return false; }

  void OnShow() override {}

  bool OnToggle() override { return false; }
};

}  // namespace rex::ui

struct ImDrawData;
struct ImFontAtlas;
struct ImGuiIO;
struct ImGuiStyle;

namespace rex::ui {

class IUISystem;
struct Style;

/** One overlay a program adds. The name sets its toggle hotkey setting ui.bind.<name>. */
struct OverlayConfig {
  std::string_view name; /**< Unique name. */
  KeyChord default_key;  /**< Default toggle chord, kNone registers no hotkey. */
  /** Creates the overlay. Called on the UI thread. */
  std::unique_ptr<ui::IDialog> (*create)(IUISystem& ui);
};

class UISettings final : public SettingOwner {
 public:
  UISettings() : SettingOwner("ui") {}

  REX_SETTING(std::string, driver, "",
              "UI modules of the program to try, as whole module names separated by commas, such "
              "as rexui-sdl3. The program uses the first one that starts. When the value is empty, "
              "it tries the UI drivers of its module list in order. With none, the program runs "
              "without a window",
              kRequiresRestart);
  REX_SETTING(
      std::string, window_title, "",
      "Window title. When empty, the program sets the title, by default to its name and the build "
      "label");
  REX_SETTING(i32, window_width, 0,
              "Window width. It applies only when ui.window_height is above 0 too. Otherwise, the "
              "window has the size of ui.resolution, or of the video mode when that is empty",
              Range{0, 16384});
  REX_SETTING(i32, window_height, 0,
              "Window height. It applies only when ui.window_width is above 0 too. Otherwise, the "
              "window has the size of ui.resolution, or of the video mode when that is empty",
              Range{0, 16384});
  REX_SETTING(bool, fullscreen, true, "Fullscreen");
  REX_SETTING(bool, fullscreen_exclusive, false, "Exclusive fullscreen");
  REX_SETTING(i32, monitor, 0,
              "Number of the display that the window opens on, counted from 1. When 0, the system "
              "chooses the display",
              Range{0, 16});
  REX_SETTING(i32, min_width, 0, "Smallest window width", Range{0, 16384});
  REX_SETTING(i32, min_height, 0, "Smallest window height", Range{0, 16384});
  REX_SETTING(std::string, aspect_ratio, "stretch", "Window shape",
              Allowed("stretch", "4:3", "5:4", "3:2", "16:10", "16:9", "21:9", "32:9"));
  REX_SETTING(
      std::string, resolution, "",
      "One value for both the window size and the video mode. A preset such as 720p, 1080p or 4k, "
      "or WxH such as 1920x1080. When empty, the ui.window_* and ui.video_mode_* settings apply");
  REX_SETTING(i32, video_mode_width, 1280, "Video mode width the title sees", Range{640, 4095},
              kRequiresRestart);
  REX_SETTING(i32, video_mode_height, 720, "Video mode height the title sees", Range{480, 4095},
              kRequiresRestart);
  REX_SETTING(f64, video_mode_refresh_rate, 60.0, "Refresh rate the title sees", Range{24.0, 240.0},
              kRequiresRestart);
  REX_SETTING(f64, cursor_hide_delay, 0.0,
              "Seconds before an idle cursor hides. When 0, the cursor never hides",
              Range{0.0, 3600.0});
};

/**
 * Owns the window, the UI thread and frame loop, ImGui, the overlays, dialogs,
 * prompts and message boxes. With no UI host module, or one with no display, it is headless. The
 * frame loop runs, message boxes only log and prompts cancel immediately.
 *
 * Window, ImGui, overlay and dialog calls belong on the UI thread. Calls marked "any thread" are
 * safe everywhere.
 */
REX_DECLARE_INTERFACE(IUISystem, 8)
/** Returns the UI settings of the user. */
  virtual UISettings& GetSettings() = 0;

  /**
   * Reports whether there is no display. Any thread.
   *
   * @return True with no UI host module or one with no display.
   */
  virtual bool IsHeadless() const = 0;

  /** Reports whether the window is open. Any thread. */
  virtual bool HasWindow() const = 0;

  /**
   * Reports whether the window has focus. Any thread.
   *
   * @return True when it does, false when headless.
   */
  virtual bool IsFocused() const = 0;

  /** Returns the video mode built from ui.resolution and ui.video_mode_*. Any thread. */
  virtual VideoMode GetVideoMode() const = 0;

  /**
   * Returns the window's native handles, for a project that presents with its own renderer, or
   * kNotFound when the window is not open.
   *
   * On Android the window is an ANativeWindow. The app loses it in the background and has
   * another one after its return. The result has the type kNone while the app has no window
   * surface. Call this again after each kMinimized and kRestored event.
   */
  [[nodiscard]] virtual Result<NativeWindow> GetNativeWindow() const = 0;

  virtual void RaiseWindow() = 0;

  /**
   * Sizes the window from the ui.window_*, ui.resolution and ui.video_mode_* settings again,
   * even when they hold the size the window last took from them. Does nothing without a window.
   * Any thread.
   */
  virtual void ApplyWindowSize() = 0;

  /** Reports whether the caller is on the UI thread. Any thread. */
  virtual bool IsUIThread() const = 0;

  /** Queues a function to run on the UI thread between frames. Any thread. */
  virtual void PostTask(MoveOnlyFunction<void()> fn) = 0;

  /**
   * Runs a function on the UI thread and waits for it. On the UI thread, the function runs
   * immediately. Any thread.
   *
   * @return False when the function did not run, because the UI system stopped or the calling
   * thread runs a setting change function.
   */
  [[nodiscard]] virtual bool RunSynchronous(MoveOnlyFunction<void()> fn) = 0;

  /**
   * Adds a listener for window and device events.
   *
   * @param listener The listener, which must outlive the returned guard.
   * @return The guard. Destroying it removes the listener and waits for a delivery in progress.
   */
  [[nodiscard]] virtual ScopeGuard AddEventListener(IUIEventListener& listener) = 0;

  /** Returns the font atlas. Fonts added to it reach the renderer with the next frame. */
  virtual ImFontAtlas& GetFonts() = 0;

  /**
   * Returns ImGui's style.
   */
  virtual ImGuiStyle& GetImGuiStyle() = 0;

  /**
   * Returns ImGui's IO, such as whether ImGui wants the keyboard.
   */
  virtual ImGuiIO& GetImGuiIO() = 0;

  /**
   * Returns the SDK's dialog style.
   */
  virtual ui::Style& GetStyle() = 0;

  /**
   * Adds overlays and registers their hotkey settings.
   *
   * @return A guard that removes the overlays and their hotkeys, or an error when a name is
   *         taken. An error adds none. Release the guard on the UI thread.
   */
  [[nodiscard]] virtual Result<ScopeGuard> AddOverlays(std::span<const OverlayConfig> overlays) = 0;

  virtual void SetOverlayVisible(std::string_view name, bool visible) = 0;

  virtual void ToggleOverlay(std::string_view name) = 0;

  /**
   * @return The overlay, or kNotFound.
   */
  [[nodiscard]] virtual Result<ui::IDialog*> GetOverlay(std::string_view name) = 0;

  /** Reports whether any overlay is shown. Any thread. */
  virtual bool IsAnyOverlayVisible() const = 0;

  /**
   * True when the UI holds the input block for an overlay, a dialog or a prompt that wants
   * exclusive input. Any thread.
   *
   * @return True while the block is held.
   */
  [[nodiscard]] virtual bool IsTitleInputBlocked() const = 0;

  /**
   * Adds a dialog drawn with the overlays.
   *
   * @param dialog The dialog, which must outlive the guard.
   * @return A guard that removes the dialog when released, taking effect immediately even inside
   * the dialog's own Draw.
   */
  [[nodiscard]] virtual ScopeGuard AddDialog(ui::IDialog& dialog) = 0;

  /**
   * Adds a dialog the UI system owns and destroys when Draw returns false or the system stops.
   */
  virtual void AddDialog(std::unique_ptr<ui::IDialog> dialog) = 0;

  /** Reports whether any dialog or prompt is open. Any thread. */
  virtual bool HasDialogs() const = 0;

  /**
   * Builds one overlay frame on the UI thread and has the renderer draw it on the calling thread.
   * Called once per presented frame. Any thread. Builds no frame while a title unloads.
   */
  virtual void DrawOverlays(IOverlayRenderer& renderer) = 0;

  /**
   * Makes the next DrawOverlays give the renderer every texture as a new one. Call it after the
   * last DrawOverlays with a renderer and before the first with another renderer or a new device.
   * Any thread.
   */
  virtual void ResetOverlayTextures() = 0;

  /**
   * Logs a message and shows it in a message box until the user closes it. With a window the
   * host module shows the box. While headless the box comes from rex::ShowMessageBox, with the
   * heading and the body joined by a blank line, unless ui.driver is none, which shows no box. Any
   * thread.
   *
   * @param type Information, warning or error.
   * @param heading The title of the message.
   * @param body The text of the message.
   */
  virtual void ShowMessage(MessageBoxType type, std::string_view heading,
                           std::string_view body) = 0;

  /**
   * Shows a message box with buttons and waits for a choice. Any thread.
   *
   * @param config The text and the buttons.
   * @return The index of the button chosen, or an error when headless or closed without a choice.
   */
  [[nodiscard]] virtual Result<u32> ShowChoice(const ui::ChoiceConfig& config) = 0;

  /**
   * Shows the host's open or save dialog and waits. Any thread.
   *
   * On Android each path is the content URI of a document, see rex::platform::IsContentURI. The
   * folder modes return an error there.
   *
   * @param config The mode, filters and start folder.
   * @return The paths chosen, empty when canceled, or an error when headless.
   */
  [[nodiscard]] virtual Result<std::vector<std::filesystem::path>> ShowFileDialog(
      const ui::FileDialogConfig& config) = 0;

  /**
   * Shows a prompt drawn in the window, such as a title's keyboard. Returns immediately. Any
   * thread.
   *
   * @param config The text, buttons and text input.
   * @param done Called once on the UI thread with the answer, canceled when there is no window or
   *        when CancelPrompts runs.
   */
  virtual void ShowPrompt(ui::PromptConfig config,
                          MoveOnlyFunction<void(ui::PromptResult)> done) = 0;

  /** Cancels every open prompt. Any thread. */
  virtual void CancelPrompts() = 0;

  /**
   * @return The displays, empty when headless.
   */
  virtual std::vector<ui::Monitor> GetMonitors() = 0;

  /**
   * Lists the host's preferred locales, most preferred first. Any thread.
   *
   * @return The locales, empty when headless.
   */
  virtual std::vector<platform::HostLocale> GetPreferredLocales() = 0;
};

}  // namespace rex::ui

/**
 * Returns the UI system of the running app, the pointer REX_INTERFACE(::rex::ui::IUISystem)
 * returns.
 *
 * @return The system, or null when the app has none.
 *
 * @code
 * if (rex::ui::IUISystem* ui = REX_UI()) {
 *   ui->SetOverlayVisible("settings", true);
 * }
 * @endcode
 */
#define REX_UI() REX_INTERFACE(::rex::ui::IUISystem)
