# UI

The UI system holds the window of the program. It opens the window, receives its keyboard, mouse and window events, draws the SDK overlays on top of each frame, and shows message boxes and prompts. The Xbox 360 had no window, so nothing in the game calls the UI system. It serves the program, the overlays and the XAM dialogs. A dialog is an ImGui window drawn in the program window, and a prompt is a dialog that puts a question to the user.

`App::GetUI()` returns the UI system as `IUISystem`, and the `rexui` system library provides it. The UI system runs on the UI thread, the thread that called `App::Init`.

## Drivers

The UI system reaches the host through a UI driver, an `IUIDriver` in a driver module named after the driver, such as `rexui-sdl3`. A UI driver provides the native window and its events, the native message boxes and file dialogs, the list of displays, the host locales and the clipboard. It never draws. The graphics driver draws the frame into the window, and the UI system draws the overlays on top with ImGui.

`ui.driver` selects the UI driver. The SDK includes the SDL3 driver, `sdl3`, which adds the `ui.sdl.video_driver` setting.

With `ui.driver = none` the program runs headless and opens no window. A game then draws no frame to the screen. With any other value, startup fails with a `kConfig` error when the driver has no display or the window does not open.

## Host Locales

`IUISystem::GetPreferredLocales` lists the host locales, most preferred first, as `rex::platform::HostLocale` values with a lowercase language and an uppercase country. It is empty when the program runs headless. `rex::platform::GetPreferredLocales` reads the same list from the operating system and needs no UI driver. It uses the preferred UI languages on Windows, `LANGUAGE`, `LC_ALL`, `LC_MESSAGES` and `LANG` on Linux, and the preferred languages of the system on macOS.

The game language is `kernel.user_language`, an XLanguage ID, such as 1 for English. At 0, XAM picks the language from the host locales. It takes the first locale that maps to a game language, and English when none maps. The locales come from the UI driver, and from the operating system when the driver gives none. To follow the language of the user's system, set `kernel.user_language` to 0 at the [title layer](../app/settings.md#layers) in `OnConfigure`.

`rex::xam::GetLanguageForLocales` makes the same choice for a set of languages that a game accepts. It returns the first of these that applies:

1. the language of the first locale that maps into the set
2. the first language of the set
3. English, when the set is empty

## Window

The `ui.*` settings set the window size, the fullscreen mode, the display and the aspect ratio. See [ui](../reference/cvars.md#ui) in the settings reference for the list.

The video mode is the display mode that the game reads, which is the resolution and refresh rate it renders for. The game reads it once at launch, and a change to a `ui.video_mode_*` setting applies at the next start.

The video mode size comes from the first of these that is set:

1. `ui.video_mode_width` and `ui.video_mode_height`, when either is set
2. `ui.resolution`
3. `ui.window_width` and `ui.window_height`, when both are above 0
4. The defaults of the two video mode size settings

The window takes its size from the first of these that is set:

1. `ui.window_width` and `ui.window_height`, when both are above 0
2. `ui.resolution`
3. The video mode size

A write of the value that a setting holds is not a change and does not resize the window. After the user resized the window by hand, the settings hold the old size, and selecting that size in a menu does nothing. Call `IUISystem::ApplyWindowSize` to size the window from the settings again.

`IUISystem::GetDisplays` lists the displays as `rex::ui::Monitor` values. `x`, `y`, `width` and `height` give the bounds of a display in desktop coordinates. `usable_x`, `usable_y`, `usable_width` and `usable_height` give the area a window can cover, without the taskbar or a dock. When the driver cannot read that area, they equal the bounds.

### Native Window

`IUISystem::GetNativeWindow` returns the native handles of the window as a `rex::NativeWindow`, for a project that presents with its own renderer. The call fails with `kNotFound` when the window is not open. The `type` field gives the host window system, and the comments of `rex/platform/native_window.h` give what the other fields hold for each type.

On Android the native window changes while the program runs. The app loses its window surface when it goes to the background and gets a new `ANativeWindow` when it returns. While the app has no surface, the call succeeds with the type `kNone` and a null `window`. A project with its own renderer calls `GetNativeWindow` again after each `kMinimized` and `kRestored` [event](#events), and creates its surface again when the window differs from the one it has. A graphics driver receives each new window through [`SetSurface`](graphics.md#presenting).

### Headless

The UI system runs headless, with no window, in two cases:

- `ui.driver` is `none` or empty. It is empty in an [`App`](../app/modules.md#selecting-drivers) that is not a `TitleApp`, unless the app or the user sets it.
- The program runs a [tool action](../app/app-lifecycle.md#tool-runs), which loads no driver.

With a UI driver that has no display, such as SDL3 with `ui.sdl.video_driver = dummy`, the program does not start.

`IUISystem::IsHeadless` reports this state. While headless:

| Call | Result |
|---|---|
| `ShowMessage` | Logs the message. Unless `ui.driver` is `none`, it shows it too, in a native box on Windows and as a line on stderr elsewhere. |
| `ShowChoice`, `ShowFileDialog` | Return an error. |
| `ShowPrompt` | Completes immediately as canceled, because a prompt needs an open window. |
| `GetDisplays` | Returns an empty list. |

`ui.driver = none` changes one more thing. When a `TitleApp` fails to start before a window opens, it shows the error in a native message box and the crash reporter shows a dialog. With `none` in the config or on the command line, neither appears. The protected `App::IsHeadlessRequested` reports this choice.

## Frame Loop

The UI thread runs the frame loop. `App::RunFrame` runs one pass. It runs the work posted with `IUISystem::PostTask`, waits up to 16 ms for window events, and delivers them. The default `App::OnRun` calls `RunFrame` until shutdown, and `TitleApp` runs the same loop while the game runs.

`IUISystem::RunSynchronous` runs a function on the UI thread and waits for it. Called on the UI thread, it runs the function immediately. After the UI system stops, it returns false and does not run the function.

A close request from the window calls `rex::app::RequestShutdown`. During shutdown, the UI thread keeps running posted work while it waits for the present thread and the guest threads to stop, so a thread that waits for the UI thread does not block the shutdown.

## Events

Code outside the input system receives window events through a listener. Implement `IUIEventListener` and add it with `IUISystem::AddEventListener`, which returns a `ScopeGuard` that removes it when destroyed.

- `OnUIEvent` receives the window events, such as resize, focus and close, as `UIEvent`.
- `OnInputEvent` receives the keyboard and mouse events as `InputEvent`.
- A press of Shift, Ctrl or Alt has the key of its side in `InputEvent::key`, such as `VirtualKey::kLShift`. `MatchesKey(VirtualKey::kShift, event.key)` is true for both sides.
- To consume a key press or a character, set `handled` on the event. The overlay hotkeys and the input system then do not receive it. A key release always reaches the input system, whatever `handled` holds.
- Wheel events carry fractional wheel steps in `scroll_x` and `scroll_y`.

A keyboard or mouse event from the UI driver takes this path:

```mermaid
flowchart TD
    D["UI driver"] --> U["IUISystem"]
    U --> C{"Held by overlay or dialog?"}
    C -- no --> L["Event listeners"]
    C -- yes --> G["ImGui"]
    L --> G
    G -- release --> I
    G --> A{"Key press or character handled?"}
    A -- yes --> X(["Not sent to IInputSystem"])
    A -- no --> H{"Overlay hotkey?"}
    H -- yes --> O["Toggle overlay"]
    H -- no --> F{"Press held by overlay or dialog?"}
    F -- yes --> X
    F -- no --> I["IInputSystem"]
```

1. An open overlay or dialog holds the keyboard or the mouse while ImGui requests that device, such as while a text field has focus. A press, character, motion or wheel turn on a held device skips the listeners.
2. ImGui receives every event, so the overlays can react to it.
3. A key press that no listener handled and that matches an overlay hotkey toggles that overlay and goes no further.
4. The input system receives the event unless an overlay or dialog holds the device, or a listener handled a key press or a character. Key and button releases always reach it, so no key stays pressed.

A window event goes to the listeners first. The UI system then passes resize and focus changes to the input system, and focus changes to the audio system for `apu.mute_unfocused`. See [Blocking Game Input While UI Is Open](input.md#blocking-game-input-while-ui-is-open) for how the console overlay and prompts hide the controllers from the game.

## Overlays and Dialogs

An overlay is an SDK window that ImGui draws on top of the game. A hotkey shows and hides it. The SDK has four:

| Overlay | Hotkey | Shows |
|---|---|---|
| Debug | F3 | Frame times and statistics |
| Settings | F4 | The settings, for editing |
| Achievements | F7 | The achievements of the game |
| Console | Backtick | The log, and a command line for settings and commands |

Each hotkey is a `ui.bind.*` setting, such as `ui.bind.console`. `IUISystem::ShowOverlay` and `IUISystem::ToggleOverlay` take an overlay name, which is `debug`, `settings`, `achievements`, `console` or the name of an added overlay. Overlays and dialogs draw only when `IUISystem::DrawOverlays` runs. The graphics system calls it once per present, so a program with no graphics driver shows none unless its own renderer calls it. A project whose renderer creates a new device calls `IUISystem::ResetOverlayTextures` before it draws the overlays with that device, and the UI system then uploads its textures again. While a game unloads, `DrawOverlays` returns without a frame.

### Adding an Overlay

Call `IUISystem::AddOverlays` from `OnInit`. The example adds an overlay that shows the frame rate.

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
    return true;  // False closes the overlay.
  }
};

static std::unique_ptr<rex::ui::IDialog> MakeStats(rex::ui::IUISystem&) {
  return std::make_unique<StatsOverlay>();
}

static constexpr rex::ui::OverlayConfig kOverlays[] = {
    {"stats", {rex::VirtualKey::kF9}, MakeStats},
};

// overlays_ is a rex::ScopeGuard member of MyApp.
rex::Result<void> MyApp::OnInit() {
  auto added = GetUI().AddOverlays(kOverlays);
  if (!added) {
    return std::unexpected(added.error());
  }
  overlays_ = std::move(*added);
  return rex::Ok();
}

void MyApp::OnShutdown() {
  overlays_.Reset();
}
```

- `AddOverlays` fails when no window is open or when a name is taken. It then adds no overlay of the list.
- `AddOverlays` returns a `rex::ScopeGuard`. Destroying or resetting the guard removes the overlays and their hotkeys, so keep it for as long as the overlays are needed. Release it on the UI thread.
- The factory function runs on the UI thread.
- `DialogBase` implements every `IDialog` function except `Draw`. Override `WantsExclusiveInput` to block game input while the overlay shows.
- The name creates the hotkey setting, here `ui.bind.stats`. A chord of `kNone` registers no hotkey.

### Adding a Dialog

A dialog is an ImGui window without a hotkey. `IUISystem::AddDialog` has two forms.

| Form | Lifetime | Use it for |
|---|---|---|
| Takes a reference, returns a `ScopeGuard` | You keep the dialog. Destroying the guard removes it. Destroy the guard before the dialog. | A dialog that is a member of your app. |
| Takes a `std::unique_ptr` | The UI system holds the dialog and destroys it after `Draw` returns false. | A dialog that closes itself, such as an error box. |

A dialog whose `WantsExclusiveInput` returns true blocks game input while it is added, as an open overlay does. The UI system reads the function again after each drawn frame, and the dialog releases the block by returning false. `IUISystem::IsExclusiveInputActive` is true while an overlay, a dialog or a prompt blocks game input.

## Prompts and Messages

| Call | Behavior |
|---|---|
| `IUISystem::ShowMessage` | Logs a message and shows it in a native message box. While headless it uses the message box of the platform, unless `ui.driver` is `none`. |
| `IUISystem::ShowChoice` | Shows a native message box with buttons and returns the index of the button pressed. |
| `IUISystem::ShowFileDialog` | Shows the native open or save dialog and returns the chosen paths. |
| `IUISystem::ShowPrompt` | Shows an ImGui prompt in the window and calls back once, later, on the UI thread, with the answer. |
| `IUISystem::CancelPrompts` | Completes every open prompt as canceled. |

A prompt does not block the calling thread. The function you pass runs once on the UI thread with the result.

```cpp
GetUI().ShowPrompt(
    {.title = "Quit", .body = "Quit the game?", .buttons = {"Quit", "Cancel"}},
    [](const rex::ui::PromptResult& result) {
      if (!result.canceled && result.button == 0) {
        rex::app::RequestShutdown(0);
      }
    });
```

- `result.canceled` is true when no button completed the prompt, such as when no window is open or `CancelPrompts` ran.
- `result.button` is the index of the pressed button.
- With `text_input` set in the `PromptConfig`, the prompt has a text field, and `result.text` holds its content.

See [Headless](#headless) for what these calls do without a display.
