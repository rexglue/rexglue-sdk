# XAM Input Exports

This page lists what each XAM input export returns. A game calls these exports to read its controllers, and they read the four users of `IInputSystem`. See [Input](../devices/input.md) for how host devices become users.

## User and Device Selection

- User index `0xFF` selects user 0.
- The flag `kXInputFlagAnyUser` (bit 30 of the query flags) selects user 0 in the state and capabilities exports. In the keystroke exports it takes a keystroke from any user. `XamInputSetState` has no flags.
- The low byte of the query flags selects device types. A state or capabilities query with device type bits set but without the gamepad bit returns `X_ERROR_DEVICE_NOT_CONNECTED`. A keystroke query takes controller keys with the gamepad bit and keyboard text with the keyboard bit.
- A user above 3, or a user with no device, returns `X_ERROR_DEVICE_NOT_CONNECTED`.

## Results

| Export | Result |
|---|---|
| `XamInputGetState` | Writes the state of the user and returns success. With a null state pointer it returns success and writes nothing, and a [short press](../devices/input.md#short-presses) stays for the next call. For user 0 with no device it writes a neutral state (the [idle pad](../devices/input.md#idle-pad)). During a [UI block](../devices/input.md#blocking-game-input-while-ui-is-open) it writes a neutral state for a user with a device. |
| `XamInputGetCapabilities`, `XamInputGetCapabilitiesEx` | Write the capabilities of the user's device. A null pointer returns `X_ERROR_BAD_ARGUMENTS`. |
| `XamInputSetState` | Sets the vibration of the user. A null pointer returns `X_ERROR_BAD_ARGUMENTS`. |
| `XamInputGetKeystroke` | Takes the next keystroke of the user. The user index is passed by value. |
| `XamInputGetKeystrokeEx` | Takes the next keystroke of the user. The user index is passed through a pointer. With `kXInputFlagAnyUser`, the keystroke comes from the first of users 0 to 3 that has one, and the export writes that user to the pointer. |
| `XamUserGetDeviceContext` | Writes 0 as the device context. Succeeds for user 0 and `0xFF`, and returns `X_E_DEVICE_NOT_CONNECTED`, the HRESULT form of `X_ERROR_DEVICE_NOT_CONNECTED`, for other users. |

Both keystroke exports zero the keystroke struct first and return one of these results on failure:

- `X_ERROR_BAD_ARGUMENTS` for a null pointer
- `X_ERROR_EMPTY` for a connected user with no keystroke queued
- `X_ERROR_DEVICE_NOT_CONNECTED` for a user with no device

In every export, a failure of the input system other than a missing device returns `X_ERROR_FUNCTION_FAILED`.

## Keystrokes

A gamepad produces keystrokes as well as state.

- Each change of a button, a trigger or a stick direction produces a keystroke.
- The last key pressed repeats while it is held.
- With `hid.mnk_passthrough` on, the keyboard produces keystrokes too. A query with the keyboard bit in its flags receives them.
