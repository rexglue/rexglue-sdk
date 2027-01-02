# UI

The UI system provides the window of your program and everything that the SDK draws on top of the game. This includes the settings and console overlays, prompts, and the dialogs that a game opens, such as the on-screen keyboard. The UI system can show the message boxes and file dialogs of the operating system.

You can use the UI system to add overlays and dialogs of your own, ask the user a question, and receive window events. The user interface inside the window is drawn with [Dear ImGui](https://github.com/ocornut/imgui).

In your app class, `GetUI()` returns the UI system as `rex::ui::IUISystem` from `rex/ui/ui_system.h`. In other code, call `REX_UI()`, which returns null when no UI system is running. Call the functions on the UI thread unless the API reference allows any thread. See [UI Thread](../app/app-lifecycle.md#ui-thread) for how to run code there.

## Window

The window opens when the program starts. You can change it with settings:

| Goal | Setting |
|---|---|
| Switch between fullscreen and a window | `ui.fullscreen` |
| Use exclusive fullscreen | `ui.fullscreen_exclusive` |
| Choose the display | `ui.monitor` |
| Set the resolution of the window and the game together | `ui.resolution` |
| Set the size of the window | `ui.window_width` and `ui.window_height` |
| Keep a fixed shape or a smallest size | `ui.aspect_ratio`, `ui.min_width` and `ui.min_height` |
| Set the title | `ui.window_title` |
| Hide the mouse pointer when it does not move | `ui.cursor_hide_delay` |

For example, the following command starts the program in a window of 1600 by 900 pixels:

```
mygame --ui.fullscreen=false --ui.window_width=1600 --ui.window_height=900
```

The window changes immediately when you change one of these settings. The game uses a new `ui.resolution` only after the next start, as explained in [Window Size and Video Mode](#window-size-and-video-mode). See [Settings](../app/settings.md#ui) for the values and defaults.

When the user closes the window, the program shuts down.

### Window Size and Video Mode

The window size and the video mode can be different. The video mode is the resolution and refresh rate that the console reports to the game. The game reads it at launch, so a change applies at the next start.

To set the video mode, use `ui.video_mode_width`, `ui.video_mode_height` and `ui.video_mode_refresh_rate`. If you set only the window size or only the video mode, the SDK uses that size for both. Each size comes from the first of these settings that has a value:

| Order | Window size | Video mode |
|---|---|---|
| 1 | `ui.window_width` and `ui.window_height`, when both are above 0 | `ui.video_mode_width` and `ui.video_mode_height`, when at least one is set |
| 2 | `ui.resolution` | `ui.resolution` |
| 3 | `ui.video_mode_width` and `ui.video_mode_height` | `ui.window_width` and `ui.window_height`, when both are above 0 |
| 4 | | The defaults of the video mode settings |

The settings do not change when the user resizes the window by hand. To return the window to the size in the settings, call `ApplyWindowSize`.

To offer a list of displays in a menu, call `GetMonitors`. Each entry contains the name, position and size of a display, the area without the taskbar or dock, and the `index` that `ui.monitor` expects.

### Using the Window in Your Own Renderer {#native-window}

If your project draws with its own renderer, call `GetNativeWindow` to get the handles that the graphics API needs:

```cpp
const auto window = GetUI().GetNativeWindow();
if (window && window->type == rex::NativeWindow::Type::kWin32) {
  auto hwnd = static_cast<HWND>(window->window);
  // Create the surface or swap chain.
}
```

The `type` field tells you which window system the handles belong to. The comments in `rex/platform/native_window.h` explain the fields for each type. The function returns an error when no window is open.

On Android, the window changes while the program runs. The app loses it in the background and gets a new one when it returns. Call `GetNativeWindow` again after each `kMinimized` and `kRestored` [event](#events). While the app has no window, the type is `kNone`. Create your surface again when the window is a different one.

## Overlays and Dialogs

An overlay is a window that the user shows and hides with a hotkey. The SDK has four:

| Overlay | Default key | Contents |
|---|---|---|
| Debug | F3 | Frame times and statistics |
| Settings | F4 | The settings of the program, which the user can change |
| Achievements | F7 | The achievements of the game |
| Console | Backtick | The log and a command line for settings and commands |

To change a hotkey, use the setting `ui.bind.` followed by the name of the overlay, such as `ui.bind.console`. To open an overlay from code, call `SetOverlayVisible` or `ToggleOverlay` with its name in lowercase:

```cpp
GetUI().SetOverlayVisible("settings", true);
```

### Adding an Overlay

Derive a class from `rex::ui::DialogBase` and draw the overlay in `Draw`. Then add it in `OnInit`. The following overlay shows the frame rate:

```cpp
#include <memory>

#include <imgui.h>
#include <rex/ui/ui_system.h>

class StatsOverlay final : public rex::ui::DialogBase {
 public:
  bool Draw(ImGuiIO& io) override {
    ImGui::Begin("Stats");
    ImGui::Text("%.1f fps", io.Framerate);
    ImGui::End();
    return true;  // Return false to close the overlay.
  }
};

static std::unique_ptr<rex::ui::IDialog> CreateStats(rex::ui::IUISystem&) {
  return std::make_unique<StatsOverlay>();
}

static constexpr rex::ui::OverlayConfig kOverlays[] = {
    {"stats", {rex::VirtualKey::kF10}, CreateStats},
};

// overlays_ is a rex::ScopeGuard member of MyApp.
rex::Result<void> MyApp::OnInit() {
  if (GetUI().HasWindow()) {
    REX_TRY(overlays_, GetUI().AddOverlays(kOverlays));
  }
  return rex::Ok();
}

void MyApp::OnShutdown() {
  overlays_.Reset();
}
```

The name of the overlay creates its hotkey setting, which is `ui.bind.stats` in this example. An overlay with the key `kNone` has no hotkey. A key press that opens or closes an overlay does not reach the game or `IInputSystem`, so choose a key that no key binding uses.

`AddOverlays` returns a guard. Keep it for as long as you need the overlays, and release it on the UI thread to remove them. The call fails when no window is open or when an overlay with the same name exists.

By default, the game continues to receive controller input while your overlay is open. To block it, override `BlocksTitleInput` and return true.

### Adding a Dialog

A dialog is a window without a hotkey. Use the same base class and add the dialog with `AddDialog`. The UI system can hold the dialog for you, which is useful for a dialog that closes itself:

```cpp
GetUI().AddDialog(std::make_unique<WelcomeDialog>());
```

The UI system removes the dialog when `Draw` returns false.

If the dialog is a member of your app class, pass a reference and keep the guard that `AddDialog` returns. Release the guard to remove the dialog, and do so before you destroy the dialog:

```cpp
welcome_guard_ = GetUI().AddDialog(welcome_);
```

Without a window, `AddDialog` does nothing.

### Drawing Overlays with Your Own Renderer

The graphics system draws the overlays and dialogs with each frame. If your project draws without a graphics module, implement `rex::IOverlayRenderer` from `rex/overlay_renderer.h` and call `DrawOverlays` once for each frame that you present. Until you do so, overlays, dialogs and prompts are not visible.

When your renderer creates a new device, call `ResetOverlayTextures` before you draw the overlays with it.

## Prompts and Message Boxes {#prompts-and-messages}

The UI system can show a message or a question in several ways:

| Goal | Function | Waits for the user |
|---|---|---|
| Ask a question or request text inside the window | `ShowPrompt` | No |
| Write a message to the log and show it in a message box of the operating system | `ShowMessage` | Yes |
| Offer several buttons in a message box of the operating system | `ShowChoice` | Yes |
| Let the user choose files or folders | `ShowFileDialog` | Yes |

You can call these functions on any thread.

A prompt appears on top of the game, in fullscreen too. Pass a function that receives the answer:

```cpp
GetUI().ShowPrompt(
    {.title = "Quit", .body = "Quit the game?", .buttons = {"Quit", "Cancel"}},
    [](const rex::ui::PromptResult& result) {
      if (!result.canceled && result.button == 0) {
        rex::app::RequestShutdown(0);
      }
    });
```

The UI system calls the function once, on the UI thread. `button` is the index of the button that the user pressed. `canceled` is true when the prompt closed without an answer, such as when no window is open. The game receives no controller input while the prompt is open.

To request text, set `text_input` to true. The prompt then has a text field and the buttons OK and Cancel, and it ignores the `buttons` list. `text` contains the input of the user, and `canceled` is true when the user pressed Cancel.

`CancelPrompts` cancels all open prompts. It closes the dialogs that the UI system holds for you too.

On Android, `ShowFileDialog` returns the content URI of each document instead of a file path, and it cannot select folders.

## Window Events {#events}

To react to the window, the keyboard or the mouse, implement `rex::ui::IUIEventListener` and add it with `AddEventListener`:

```cpp
#include <rex/ui/ui_event.h>

class PauseKey final : public rex::ui::IUIEventListener {
 public:
  void OnUIEvent(const rex::ui::UIEvent& event) override {
    if (event.GetType() == rex::ui::UIEvent::Type::kMinimized) {
      // The user minimized the window.
    }
  }

  void OnInputEvent(rex::InputEvent& event) override {
    if (event.type == rex::InputEvent::Type::kKeyDown && event.key == rex::VirtualKey::kPause) {
      event.handled = true;
    }
  }
};

// listener_ is a rex::ScopeGuard member of MyApp, and pause_key_ is a PauseKey member.
listener_ = GetUI().AddEventListener(pause_key_);
```

Release the guard before you destroy the listener. Both functions run on the UI thread.

Set `handled` on a key press to stop it. The overlay hotkeys and the game then do not receive it. This works for key presses and typed characters only. Key releases always reach the game, so no key stays pressed.

While an overlay or dialog uses the keyboard or the mouse, such as when the user types in a text field, the listener receives no presses, characters or movement from that device.

The keyboard reports the left and right modifier keys separately, such as `kLShift`. To accept both sides, call `rex::MatchesKey(rex::VirtualKey::kShift, event.key)`.

To read the current state of a key instead of an event, see [Reading Input in a Program](input.md#reading-input-in-a-program).

## System Language {#host-locales}

`GetPreferredLocales` returns the languages that the user prefers in the operating system, with the most preferred language first. Use it to choose the language of your own menus. The list is empty in `OnConfigure` and in a program without a window. In these cases, call `rex::platform::GetPreferredLocales` from `rex/platform/locale.h`, which reads the languages from the operating system.

To run the game in the same language, set `kernel.user_language` to 0 in `OnConfigure`:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  return settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0");
}
```

The game then gets the first preferred language that the console supports, or English if there is none.

If a game supports only some languages, call `rex::xam::GetLanguageForLocales` from `rex/xam/language.h`. Pass the list from `rex::platform::GetPreferredLocales` and the list of the languages that the game supports. The function returns the first preferred language that the game supports, or the first language in your list if there is none. Write the result to `kernel.user_language` as a number.

## Running Without a Window {#headless}

Set `ui.driver` to `none` to run a program without a window, for example on a server or in an automated test. This is called headless mode. To run a game without a GPU as well, use the null graphics module:

```
mygame --ui.driver=none --gpu.driver=rexgpu-xenos-null
```

A program with no UI module in its [module list](../reference/cmake.md#module-list) runs headless too, and so does a [tool action](../app/app-lifecycle.md#tool-runs).

`IsHeadless` returns true in this mode, and the functions of the UI system behave as follows:

| Function | Result without a window |
|---|---|
| `ShowMessage` | Writes the message to the log. |
| `ShowPrompt` | Cancels the prompt immediately. |
| `ShowChoice`, `ShowFileDialog`, `AddOverlays`, `GetNativeWindow` | Return an error. |
| `GetMonitors`, `GetPreferredLocales` | Return an empty list. |

With any value of `ui.driver` other than `none`, `ShowMessage` logs the message, and shows a message box on Windows or writes the message to the standard error stream on other systems. This applies to a tool action and to a program that derives from `App`. To write the messages only to the log, set `ui.driver` to `none`.

With `none`, a game that fails to start shows no message box, and the crash reporter shows no dialog. Read the log to find the reason.

## Replacing the UI Module

The module `rexui-sdl3` creates the window with SDL3. To use a different window library, write a module that implements `rex::ui::IUIDriver` from `rex/ui/ui_driver.h`. The module provides the window and its events, message boxes and file dialogs, the list of displays, the preferred languages and the clipboard. It does not draw. See [Replace an SDK Module](../modules/creating-modules.md#replace-an-sdk-module).

## Troubleshooting

| Problem | Solution |
|---|---|
| The program does not start and reports `ui.driver selects a driver, but it has no display or the window did not open`. | Start the program in a desktop session, or set `ui.driver` to `none`. Remove `ui.sdl.video_driver` if it is set to `dummy`. |
| Overlays do not appear. | Select a graphics module with video output in `gpu.driver`. With your own renderer, call `DrawOverlays`. |
| A hotkey does nothing. | Check the `ui.bind` settings. A listener that sets `handled` stops the hotkey. |
| The window opens on the wrong display. | Set `ui.monitor`. The log contains a warning when the number is higher than the number of displays. |
