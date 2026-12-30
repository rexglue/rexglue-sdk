# Input

The input system connects the controllers, keyboard and mouse of the user to the game. An Xbox 360 game reads up to four controllers, and the input system maps the devices of the PC to them. In a program that runs a game, gamepads work without setup.

You can change how devices behave with settings, read input in your own code, and add support for other devices with a module.

## Supported Devices

| Device | Provided by | Platform |
|---|---|---|
| Gamepads and other controllers that SDL supports | The input module `rexhid-sdl3` | All |
| Xbox controllers and other XInput devices | The input module `rexhid-xinput` | Windows |
| Keyboard and mouse | The window. See [Keyboard and Mouse](#keyboard-and-mouse). | All |

The [module list](../reference/cmake.md#module-list) of your program contains the input modules that it supports, and the input system uses all of them. To use only some of them, set `hid.drivers` to their names:

```
mygame --hid.drivers=rexhid-sdl3,rexhid-xinput
```

When two modules find the same gamepad, the input system uses it once, through the module that is listed first. For special controllers, such as guitars and dance pads, the game receives the type of the controller.

### Gamepad Mappings

SDL has built-in mappings for common gamepads. To add a mapping for another gamepad, place a file in the SDL format with the name `gamecontrollerdb.txt` in the [app folder](../filesystem/filesystem.md#app-folder). To use a different file, set `hid.sdl.mappings_file`. A relative path starts at `app.root`.

A gamepad that SDL cannot map does not work, and the log contains a warning with its name.

### Controller Slots

The game identifies its controllers by the numbers 0 to 3. The SDK calls such a number a user, written as user 0 to user 3.

A gamepad gets its user when it connects and keeps it until it disconnects:

- On Windows, a gamepad with an XInput slot gets the user with the same number, if it is free.
- Every other gamepad gets the lowest free user.
- A fifth gamepad is not used.

To let every gamepad control user 0, turn on `hid.all_pads_as_user_0`. When several devices share a user, a button counts as pressed if it is pressed on any of them. For each trigger and stick axis, the larger movement counts.

### Idle Pad

User 0 always has a controller. When no device is connected, the game reads an idle pad, which is a virtual gamepad with nothing pressed. A game that waits for a controller at startup can therefore continue.

## Keyboard and Mouse

The keyboard and mouse can act as a gamepad for user 0. The `hid.keyboard_as_pad` setting turns this on, and `hid.mouse_as_right_stick` moves the right stick with the mouse. For example, add these lines to the config file:

```toml
[hid]
keyboard_as_pad = true
mouse_as_right_stick = true
```

To turn it on by default in your program, write the setting in `OnConfigure`. The user can change it in the config file or the settings overlay:

```cpp
rex::Result<void> MyApp::OnConfigure(rex::SettingsRegistry& settings) {
  return settings.SetText(rex::SettingLayer::kTitle, "hid.keyboard_as_pad", "true");
}
```

If the game accepts text from a keyboard, turn on `hid.keystroke_passthrough` to send it the keys as keystrokes. The keyboard and mouse then do not act as a gamepad, even when `hid.keyboard_as_pad` is on.

### Key Bindings

Each button and stick direction has a setting that starts with `hid.keybind_`. See [Settings](../app/settings.md#hid) for the list and the default keys. The user can change the keys in the [settings overlay](../app/settings.md#settings-overlay) or in the config file:

```toml
[hid]
keybind_a = "Space,LMB"
keybind_dpad_up = "Shift+Up"
```

The value is a list of keys separated by commas, and each of them presses the button. An empty value removes the binding. If a value contains an error, the previous keys stay in use and the log contains a warning.

Key names are case sensitive:

| Input | Names |
|---|---|
| Letters and digits | `A` to `Z`, `0` to `9` |
| Function keys | `F1` to `F24` |
| Arrow keys | `Up`, `Down`, `Left`, `Right` |
| Editing keys | `Return`, `Space`, `Tab`, `Backspace`, `Escape`, `Insert`, `Delete`, `Home`, `End`, `PageUp`, `PageDown` |
| Punctuation | `Backtick`, `Minus`, `Plus`, `Comma`, `Period`, `Semicolon`, `Quote`, `Slash`, `Backslash`, `LBracket`, `RBracket` |
| Number pad | `Numpad0` to `Numpad9`, `NumpadPlus`, `NumpadMinus`, `NumpadStar`, `NumpadSlash`, `NumpadPeriod` |
| Modifier keys | `Shift`, `Ctrl` and `Alt` for both sides, or `LShift`, `RShift`, `LCtrl`, `RCtrl`, `LAlt` and `RAlt` for one side |
| Lock and system keys | `CapsLock`, `NumLock`, `ScrollLock`, `PrintScreen`, `Pause` |
| Mouse buttons | `LMB`, `RMB`, `MMB`, `Mouse4`, `Mouse5` |

Put `Shift+`, `Ctrl+` or `Alt+` before a key to require a modifier. The names for one side, such as `LShift`, work only as a key of their own.

A key without a modifier does not work while the user holds `Shift`, `Ctrl` or `Alt`, unless a binding uses that modifier as a key of its own. When two held combinations use the same key, the one with more modifiers counts. In the example above, `Shift+Up` presses up on the D pad. It does not move the right stick, which `Up` alone does by default.

## Changing Input Behavior

| Goal | Setting |
|---|---|
| Ignore small movements of a worn stick | `hid.left_stick_deadzone` and `hid.right_stick_deadzone` |
| Use gamepads while another window has focus | `hid.background_input` |
| Send the guide button to the game | `hid.guide_button` |
| Turn off vibration | `hid.vibration` |
| Change the speed of the mouse | `hid.mouse_sensitivity` |
| Report button presses that end before the game reads them | `hid.keep_short_presses` |

See [Settings](../app/settings.md#hid) for the values and defaults.

A deadzone is a circle around the center of the stick. While the stick is inside the circle, the game reads 0 for both axes. Values outside the circle do not change.

### Short Presses

A game reads the gamepad at intervals. A button that the user presses and releases between two reads would be lost. With `hid.keep_short_presses`, the next read reports the button as pressed once.

A short press is discarded when more than 100 ms pass between the two reads. The same applies when, before the second read, the window gets or loses focus, a gamepad with the same user number connects or disconnects, or a dialog blocks the input of the game. A short press of a D pad direction is discarded while the opposite direction is held.

The setting applies to buttons only, not to triggers and sticks.

## Reading Input in a Program

Use `IInputSystem` to read input in your own code, such as in an overlay or a tool:

```cpp
#include <rex/hid/input_system.h>

if (auto* input = REX_INPUT()) {
  const auto pad = input->ReadPadState(0);
  if (pad && (pad->state.buttons & rex::hid::kPadStart) != 0) {
    // Start is held on the first controller.
  }
  if (input->IsKeyDown(rex::VirtualKey::kF9)) {
    // F9 is held.
  }
}
```

In your app class, `GetInput()` returns the same interface. You can call these functions on any thread:

| Goal | Function |
|---|---|
| Read the buttons, triggers and sticks of a user | `ReadPadState` |
| Read them and leave short presses for the next `ReadPadState` call | `PeekPadState` |
| Get the buttons pressed since the last call | `TakePadPresses` |
| Find out which type of gamepad a user has, for example to show matching button icons | `GetPadInfo` |
| Set the vibration motors | `SetVibration` |
| Read a key or a mouse button | `IsKeyDown`, `IsMouseButtonDown` |
| Read the pointer position and the wheel | `GetPointerState`, `TakeWheel` |

`ReadPadState` succeeds for user 0 even without a gamepad, because of the [idle pad](#idle-pad). `GetPadInfo` returns an error when the user has no real gamepad.

Each thread that calls `ReadPadState` receives a [short press](#short-presses) once, so a call on your own thread does not remove the press for the game. Functions that start with `Take` clear what they return. Call each of them from one place in your program. While an overlay or dialog uses the keyboard or the mouse, `IInputSystem` does not receive new presses of that device. To receive key presses as events, see [Window Events](ui.md#events).

### Connection Changes

The SDK notifies the game when a controller connects or disconnects. To receive the same changes, call `AddPadConnectionListener` and keep the guard that it returns:

```cpp
// connection_ is a rex::ScopeGuard member of MyApp.
connection_ = GetInput().AddPadConnectionListener([](rex::u32 user, bool connected) {
  REXLOG_INFO("user {} {}", user, connected ? "connected" : "disconnected");
});
```

Destroy the guard to stop the calls. The function runs on the thread that finds the change. The input system finds changes only when the game or your code reads a gamepad. The keyboard and mouse count as a controller while they act as a gamepad, and the idle pad does not count.

### Blocking Game Input While UI Is Open

While the user works in a dialog, the game must not react to the same buttons. The console overlay, prompts and the system dialogs of the game block the input of the game automatically. Your own overlay or dialog does the same when its `BlocksTitleInput` function returns true. See [Overlays and Dialogs](ui.md#overlays-and-dialogs).

For UI that you draw without the UI system, call `BlockTitleInput` when it opens and `UnblockTitleInput` when it closes. During a block, connected controllers stay connected and read as if nothing is pressed. `ReadPadState` returns the same neutral state to your own code. A button that is held when the block ends counts again only after the user releases it.

### Pointer Mode

Call `SetPointerMode` to choose how the mouse pointer behaves in the window:

| Mode | Behavior |
|---|---|
| `PointerMode::kFree` | The pointer is visible and moves freely. This is the default. |
| `PointerMode::kHidden` | The pointer is hidden. Use it when the game draws its own pointer. |
| `PointerMode::kLocked` | The pointer is hidden and stays in the window. Read the movement with `TakeMotion`. |

The pointer is always free while the window has no focus, an open overlay uses the mouse, or game input is blocked. It is locked while the mouse moves the right stick. Your mode applies again afterwards.

A dialog that you add with `AddDialog` frees the pointer only when its `BlocksTitleInput` function returns true.

## Adding Key Bindings to a Program

If your program has actions of its own, you can let the user choose the keys. Create a binding set, which adds one setting for each action:

```cpp
#include <rex/hid/binding.h>

static constexpr rex::hid::BindingConfig kBindings[] = {
    {.name = "photo", .defaults = "F9,PadBack", .description = "Take a photo"},
    {.name = "map", .defaults = "M", .description = "Open the map"},
};

// bindings_ is a std::unique_ptr<rex::hid::IBindingSet> member of MyApp.
rex::Result<void> MyApp::OnInit() {
  bindings_ = GetInput().CreateBindingSet(kBindings, "bind");
  return bindings_->Register(REX_SETTINGS());
}

void MyApp::OnShutdown() {
  bindings_.reset();
}
```

This example adds the settings `bind.photo` and `bind.map`. The user can change them in the config file, or in the settings overlay while `hid.keyboard_as_pad` is on. The overlay replaces all inputs of a binding with the one key or mouse button that the user presses.

Destroy the set in `OnShutdown`, because it must not outlive the input system.

The binding set only stores the inputs. To find out whether an action is active, compare its inputs with the state of the devices:

```cpp
const auto& input = GetInput();
for (const rex::InputSource& source : bindings_->GetSources(0)) {
  if (source.type == rex::InputSourceType::kKey &&
      input.IsKeyDown(static_cast<rex::VirtualKey>(source.code)) &&
      rex::HasFlags(input.GetModifiers(), source.modifiers)) {
    // A key of the photo action is held.
  }
}
```

The example reads keyboard keys. Mouse buttons have the type `kKey` too, but you read them with `IsMouseButtonDown`. Compare the types `kMouseWheel`, `kPadButton` and `kPadStick` with the wheel and the gamepad state.

In addition to the keys in [Key Bindings](#key-bindings), a binding of your program can contain the following names. The `hid.keybind_` settings ignore them.

| Input | Names |
|---|---|
| Mouse wheel | `WheelUp`, `WheelDown` |
| Gamepad buttons | `PadA`, `PadB`, `PadX`, `PadY`, `PadStart`, `PadBack`, `PadLB`, `PadRB`, `PadLT`, `PadRT`, `PadLS`, `PadRS` |
| D pad | `PadDUp`, `PadDDown`, `PadDLeft`, `PadDRight` |
| Stick directions | `LStickUp`, `LStickDown`, `LStickLeft`, `LStickRight`, `RStickUp`, `RStickDown`, `RStickLeft`, `RStickRight` |
| Whole sticks | `LStick`, `RStick` |

If the text of a binding contains an error, the binding keeps its previous inputs. `TakeParseErrors` returns the messages.

### Binding a Stick

Set `axes` to bind the four directions of a stick in one setting:

```cpp
{.name = "camera", .defaults = "Up,Down,Left,Right,RStick", .description = "Move the camera",
 .axes = rex::hid::PadStick::kRight},
```

The position in the list selects the direction. Your program decides which direction each position has. Positions 1 to 4 hold the first key of each direction, and positions 5 to 8 hold a second key. Leave an item empty to skip a position. A whole stick, such as `RStick`, does not use a position.

### Building a Bindings Menu

The settings overlay lets the user change bindings, but you can write a menu of your own. To let the user press the new key, create a binding capture with `CreateBindingCapture` and use it on the UI thread:

1. Call `Begin` to start the capture.
2. Call `Poll` in each frame until it returns an input or `WasCanceled` returns true. The user cancels the capture by holding Escape.
3. Store the input in a binding with `SetSource`.

To capture gamepad buttons too, pass the buttons that are held to `SetPadButtons` before each call to `Poll`.

Call `Register` and `Unregister` of the binding set on the UI thread. You can call its other functions on any thread.

Call `FindConflicts` to warn the user when another action uses the same input. By default, all bindings with the same `group` can conflict. You can change this in the `BindingConfig`:

- Give actions that are never active together, such as those of a menu and of the game, a different `group`.
- When an action is active in several contexts, set one bit for each context in `conflict_mask`. If both bindings have a mask, they conflict when they share a bit, and their groups do not count.
- List actions that may use the same input in `shares_with`.

## Adding an Input Source

To support a new type of device, or to send input from a script or the network, write an [input module](../modules/creating-modules.md#replace-an-sdk-module). The module reports its gamepads and their state, and the input system assigns them to users like any other gamepad.

The following module adds a gamepad that presses A every other second:

```cpp
// auto_pad.cpp
#include <chrono>
#include <vector>

#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/module.h>

class AutoPad final : public rex::Module, public rex::hid::IInputDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName{"rexhid-autopad"})
  REX_SERVES(rex::hid::IInputDriver)

  // Return a different number after a gamepad connects or disconnects.
  rex::u64 GetDeviceRevision() const override { return 1; }

  void EnumerateDevices(std::vector<rex::hid::PadDevice>& out) override {
    out.clear();
    rex::hid::PadDevice& pad = out.emplace_back();
    pad.id = kPad;
    pad.name = "Auto Pad";
  }

  rex::Result<rex::hid::PadState> GetDeviceState(rex::hid::PadDeviceID) override {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(now).count();
    rex::hid::PadState state;
    if (seconds % 2 == 0) {
      state.buttons = rex::hid::kPadA;
    }
    return state;
  }

  rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(rex::hid::PadDeviceID) override {
    rex::hid::PadCapabilities capabilities;
    capabilities.supported.buttons = rex::hid::kPadA;
    return capabilities;
  }

  rex::Result<void> SetDeviceVibration(rex::hid::PadDeviceID,
                                       const rex::hid::PadVibration&) override {
    return rex::Ok();
  }

 private:
  static constexpr rex::hid::PadDeviceID kPad{1};
};

REX_DECLARE_MODULE(AutoPad)
```

Build the module with `rexglue_add_module(rexhid-autopad auto_pad.cpp)` and add it to `SUPPORTED_DRIVERS` in the module list:

```cmake
  SUPPORTED_DRIVERS rex::hid-sdl3 rexhid-autopad
```

To load the module only while the program runs, add it to `ON_DEMAND_MODULES` instead and call `Load`. See [While the Program Runs](../modules/creating-modules.md#while-the-program-runs). The input system then uses it in addition to the other modules.

The input system makes one call at a time, but the calls can come from any thread. Return an error of the category `kNotFound` for a gamepad that is no longer connected. Report the raw values of the device, because the input system applies the deadzones and the other settings.

## Troubleshooting

| Problem | Solution |
|---|---|
| The log contains `"..." has no gamepad mapping`. | Add a mapping for the gamepad. See [Gamepad Mappings](#gamepad-mappings). |
| The log contains `SDL GameControllerDB: file '...' does not exist`. | Ignore the warning unless you need extra mappings. The file is optional. |
| The program does not start and reports `no input driver of hid.drivers started`. | None of the input modules started. The warnings before the error contain the reason for each module. |
| The gamepad controls the wrong user. | Connect the gamepads in the order you want, or turn on `hid.all_pads_as_user_0`. |
| Keys do not reach the game. | Turn on `hid.keyboard_as_pad`, click the window to give it focus, and close open overlays. |

See [Export Status Codes](../appendix/file-exports.md#xam-input-exports) for the values that the input functions of the console return to the game.
