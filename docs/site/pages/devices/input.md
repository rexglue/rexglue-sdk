# Input

An Xbox 360 game reads controllers through the XAM input exports, such as `XamInputGetState`. Each call reads one of four users. A user is a controller slot, 0 to 3, that the console assigns to a connected controller. The input system of the SDK maps host devices, such as gamepads, the keyboard and the mouse, to these four users.

`App::GetInput()` returns the input system as `IInputSystem`, and the `rexhid` system library provides it. Its calls are safe from any thread, except the calls that change a binding set (see [Adding App Key Bindings](#adding-app-key-bindings)), which must run on the UI thread.

## Drivers

An input driver reports the connected devices and their raw state. The input system merges the reports of all drivers, removes duplicates, assigns users and applies deadzones:

```mermaid
flowchart LR
    GP["Gamepad"] --> SDL["rexhid-sdl3"]
    GP --> XI["rexhid-xinput"]
    SDL --> IS["IInputSystem"]
    XI --> IS
    KB["Keyboard and mouse"] --> UI["IUISystem"]
    UI -- "window events" --> IS
    IS -- "users 0 to 3" --> XAM["XAM input exports"]
```

`hid.drivers` lists the input drivers in priority order, separated by commas. When two drivers see the same pad, the driver listed first wins. If a driver fails to load, the SDK logs a warning and starts the others. Startup fails when the list names drivers and none loads. See [Driver Modules](../appendix/binaries-and-modules.md#driver-modules) for the input drivers.

- The SDL3 driver reads gamepads through SDL. A relative `hid.sdl.mappings_file` is relative to `app.root`. With an empty path, the driver loads no extra mappings file. For a pad that has no entry in the SDL mappings or in the file, SDL builds a mapping from the buttons and axes that the host reports, where the host reports them. A pad with no mapping after that cannot be used, and the driver logs a warning with its name.
- The XInput driver runs on Windows and reports the guide button.

The keyboard and the mouse do not come from an input driver. The UI system receives them as window events and forwards them to the input system.

### Idle Pad

The input system always adds the idle pad, a virtual gamepad on user 0 with no button pressed. While no real device is on user 0, a state read for user 0 succeeds with a neutral state, so a game that waits for a controller at startup continues. The idle pad does not count as connected, so it raises no [connection change](#connection-changes).

## Users

Two drivers can report the same gamepad, such as an Xbox controller that both SDL and XInput see. The input system treats two reports as the same device when they share an XInput slot, or the same serial number, vendor and product. It then uses the copy from the driver listed first in `hid.drivers`.

The input system assigns users to devices in this order:

1. A device with XInput slot 0 to 3 takes the user of that number, if it is free.
2. Every other device takes the lowest free user.

A device keeps its user while it stays connected. A fifth device gets no user. Three cases always use user 0:

- every device, when `hid.shared_pads` is on
- the keyboard and mouse gamepad, the virtual gamepad that the keyboard and mouse control (see [Keyboard and Mouse](#keyboard-and-mouse))
- the idle pad

When several devices share a user, the input system merges their state:

- The buttons combine, so a button reads pressed when any device presses it.
- Each trigger and each stick axis takes the value with the larger magnitude.

### Deadzones

A worn stick reports small values when it rests at the center. `hid.left_stick_deadzone` and `hid.right_stick_deadzone` set a radial deadzone for each stick, as a fraction of the full stick range. The deadzone is a circle around the center. While the stick is inside the circle, both axes read 0. Values outside pass unchanged, without rescaling. The value 0 leaves the stick unchanged. The SDK applies no other deadzone to the stick values.

### Short Presses

A game reads a gamepad at intervals. A button that is pressed and released between two reads is up in both, and the game misses the press. With `hid.keep_short_presses` on, the second read reports the button as pressed, once. The press is discarded in these cases:

- More than 100 ms pass between the two reads.
- The window gets or loses focus before the second read.
- [UI blocks the game input](#blocking-game-input-while-ui-is-open) before the second read.
- A device of the user connects or disconnects before the second read.
- The opposite D pad direction is held at the second read.

The setting applies to the buttons in the state of a gamepad. A trigger, a stick direction or a [keystroke](../appendix/xam-input-exports.md#keystrokes) of a gamepad is not kept.

## Keyboard and Mouse

The keyboard and mouse can stand in for a gamepad, or reach the game as a keyboard:

- With `hid.mnk_mode` on, the keyboard and mouse gamepad, a virtual gamepad on user 0, maps keys to buttons and sticks through the `hid.keybind_*` settings. `hid.mnk_mouse` moves the right stick with the mouse.
- With `hid.mnk_passthrough` on, the game gets a keyboard device that sends the raw keystrokes, even when `hid.mnk_mode` is on. User 0 then stays free for a gamepad.

All three settings are off by default. A program for users without a gamepad sets `hid.mnk_mode` to true at the [title layer](../app/settings.md#layers) in `OnConfigure`.

The keyboard and mouse gamepad reads neutral while the window has no focus or a UI overlay holds the mouse. Gamepads read neutral while the window has no focus, and their presses are discarded, unless `hid.background_input` is on. A button held when focus returns reads held immediately.

### Key Bindings

Each `hid.keybind_*` setting is a binding, a comma separated list of key chords, such as `Semicolon,Space` or `Shift+Up`. Any chord in the list presses the button.

- Key names are case sensitive.
- A modifier key alone, such as `Shift`, `Ctrl` or `Alt`, is a chord of its own. The left and the right key both press it.
- `LShift`, `RShift`, `LCtrl`, `RCtrl`, `LAlt` and `RAlt` each name the key on one side. They can't stand before a `+`, so `Shift+W` is a chord and `LShift+W` does not parse.
- Holding a modifier that is bound alone does not stop chords that do not include it, so `W` still presses its button while Shift is held.
- When two chords on the same key are held, the one with more modifiers wins. With `Shift` bound alone, `Shift+Up` presses its own binding (D pad up by default) and not the binding of `Up`.
- A chord can't name its modifier twice, as in `Shift+Shift` or `Shift+LShift`.
- An empty value unbinds the button.
- If an item does not parse, the SDK logs a warning and the binding keeps its previous keys.
- The keyboard and mouse gamepad ignores gamepad and wheel items.

`IInputSystem::GetKeyBindings` returns the 25 keybind settings as one `rex::hid::IBindingSet`, which the settings overlay edits. See [hid](../reference/cvars.md#hid) in the settings reference for the list and the default keys.

### Pointer Mode

`IInputSystem::SetPointerMode` sets how the mouse pointer behaves in the window:

- `PointerMode::kFree`, the default, shows the pointer and lets it move freely.
- `kHidden` hides the pointer, for a game or overlay that draws its own.
- `kLocked` hides the pointer, keeps it in the window and reports motion as deltas.

The mode you set is a request. The SDK overrides it in these cases and applies your mode again when the case ends:

- The window has no focus, a UI overlay or dialog requests the mouse, or the UI holds an input block (see [Blocking Game Input While UI Is Open](#blocking-game-input-while-ui-is-open)). The pointer is then free.
- `hid.mnk_mode` and `hid.mnk_mouse` are both on and the window has focus. The pointer is then locked.

## Window Events

The UI system forwards the keyboard, mouse, focus and resize events of the window to the input system. An open overlay or dialog can hold the keyboard or the mouse, and a key that triggers an overlay hotkey never reaches the input system. See [Events](ui.md#events) for the order in which the UI system delivers each event.

## XAM Input Exports

The game reads its users through the XAM input exports. See [XAM Input Exports](../appendix/xam-input-exports.md) for the result of each export.

### Connection Changes

On the console, the system notifies a game when a controller connects or disconnects. The runtime sends the notification `kXNotificationSystemInputDevicesChanged` to the game on each change.

Other code can watch the same changes. `IInputSystem::OnConnectionChange` registers a function that receives the user and whether a device is now connected, and returns a `ScopeGuard` that unregisters it when destroyed.

- The function runs on the thread that found the change, with no lock held.
- The input system finds a change when it reads the devices, which happens when the game or other code reads input, not when a device is plugged in.
- The keyboard and mouse gamepad counts as connected with `hid.mnk_mode` on, unless `hid.mnk_passthrough` is on as well.

### Blocking Game Input While UI Is Open

While the user works in a piece of UI, the game must not react to the same controller. Four kinds of UI block game input while they are open:

- a XAM dialog
- the console overlay
- a prompt
- an added dialog whose `WantsExclusiveInput` returns true

Each calls `IInputSystem::AcquireUIBlock`. Blocks nest, and the game gets input again when the last block is released. During a block:

- A user with a device reads a neutral state, and a user without one reads as not connected.
- Vibration works.
- Buttons held when the block ends stay masked until they are released, so the press that closed the dialog does not reach the game.

## Reading Input from an App

Host code that is not part of the game, such as an overlay or a tool, reads input from `IInputSystem`.

- `IsKeyDown` returns the state of one key.
- `GetState` returns the state of a user's gamepad, with the [short presses](#short-presses) since the last call. Each thread that calls it gets a short press once.
- `PeekState` returns the state of a user's gamepad without the short presses, and leaves them for `GetState`.
- `TakePadPresses` returns the pad buttons pressed since the last call. A press and release between two calls is reported too. It applies the same guide masking, shared pads setting and UI block as `GetState`. Presses made during a UI block are discarded.
- `GetPointer` returns the pointer position, and `TakeMotion` and `TakeWheel` return the motion and wheel turns since the last call. The wheel counts whole steps (notches) and carries the remaining fraction to the next turn. While the window has no focus, a pointer move leaves the position and the moved flag unchanged and a wheel turn is not counted.
- `ParseVirtualKey`, `VirtualKeyToString`, `ParseInputSource`, `InputSourceToString`, `ParseKeyChord` and `FormatKeyChord` convert keys, inputs and chords to and from text.

`IInputSystem` has no call that sets gamepad state. To add an input source, write an input driver, a class that implements `rex::hid::IInputDriver` from `rex/hid/input_driver.h`. The class is a module (see [Write a Module](../app/modules.md#write-a-module)). Add its driver name to `hid.drivers`.

## Adding App Key Bindings

An app declares its own bindings with `IInputSystem::CreateBindingSet`, which returns a `rex::hid::IBindingSet` from `rex/hid/binding.h`. Each binding is one `BindingConfig`.

| Field | Meaning |
|---|---|
| `name` | The name of the binding. The setting is the scope, a dot and this name. |
| `defaults` | The default inputs, as a comma separated list. |
| `description` | A text that states what the binding does. |
| `group` | A number of your choice that groups bindings for conflicts. |
| `axes` | The stick that the binding sets, or `PadAxes::kNone` for a plain list of inputs. Optional. |
| `conflict_mask` | The bits of the contexts in which the binding is active, such as menu and gameplay. Optional. |
| `shares_with` | Names of other bindings in the set that may use the same input. Names that are not in the set are ignored. Optional. |

Two bindings conflict when they use the same input and are related. `FindConflicts` reports the conflicts.

- When both bindings have a nonzero `conflict_mask`, they are related when the masks share a bit. The groups do not count.
- When either mask is 0, they are related when they have the same `group`.
- Two bindings are never related when either lists the other in `shares_with`.

```cpp
static constexpr rex::hid::BindingConfig kBindings[] = {
    {"jump", "Space,PadA", "Jump", 1},
};

rex::Result<void> MyApp::OnInit() {
  bindings_ = GetInput().CreateBindingSet(kBindings, "bind");
  REX_TRY_VOID(bindings_->Register(REX_SETTINGS()));
  return rex::Ok();
}
```

The example sets group 1 and leaves out the stick and the mask. `bindings_` is a `std::unique_ptr<rex::hid::IBindingSet>` member of the app. The set must not outlive the input system, so reset the member in `OnShutdown`.

- Each binding becomes a string setting named after the scope and the binding, here `bind.jump`. The settings overlay captures a key press for it.
- A stick binding is a list of up to eight keys in fixed positions. Positions 1 to 4 are the first key of each of the four directions, and positions 5 to 8 are the second key of each direction. Each item fills the next position, and an empty item skips one. A whole stick input such as `LStick` takes no position.
- Call `Register`, `Unregister`, `SetSource`, `SetSources`, `Clear`, `Reset` and `ResetGroup` on the UI thread.
- `FindConflicts` returns the index of every related binding that uses an input, in index order, and an empty list when there is none. `ResetGroup` resets one group only.
- If any item of the text of a binding does not parse, the set rejects the whole text. `TakeParseErrors` returns a message for each bad item.
- `FindBySetting` returns the binding index for a setting name, such as `bind.jump`.
