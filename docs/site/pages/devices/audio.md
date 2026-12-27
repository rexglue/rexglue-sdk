# Audio

The audio system plays the sound of a game on the audio device of your computer. It works without setup. You can change the volume and the speaker levels, play your own sounds with those of the game, and send the output to a module that you write.

## Choosing an Audio Module

An audio module plays sound with one host API. The `apu.driver` setting selects it. The SDK contains the module `sdl3`, which uses the default output device of the operating system.

Set the value to `none` to run without sound. The game continues to run at its normal speed:

```
mygame --apu.driver=none
```

The value can contain several names separated by commas, and the SDK uses the first module that loads. The program does not start when none of them loads. See [Host Modules](../modules/index.md#host-modules) for the library that belongs to each value.

## Volume and Speakers

The following settings change the output. See [Settings](../app/settings.md#apu) for their values and defaults.

| Goal | Setting |
|---|---|
| Change the volume | `apu.gain` |
| Mute the sound | `apu.mute` |
| Mute the sound while another window has the focus | `apu.mute_unfocused` |
| Change the level of the center, surround or low frequency speakers | `apu.center`, `apu.surround` and `apu.lfe` |
| Use stereo output on a surround device | `apu.force_stereo` |
| Silence streams that are too loud | `apu.peak_limit` |
| Change how much sound the game can prepare in advance | `apu.max_queued_frames` |

The SDK plays 5.1 surround sound when the device supports it. On a stereo device, it combines the channels into two and leaves out the low frequency channel. The speaker level settings have no effect on stereo output.

A fault in a game or a hook can produce loud noise. `apu.peak_limit` fades out a stream that stays above the limit and fades it in again when the level returns to normal. The SDK silences sound data that contains invalid numbers, even when no limit is set.

## Playing Your Own Sound

To play sound, open a stream and submit frames of samples to it. The audio system mixes your stream with the sound of the game:

```cpp
#include <array>

#include <rex/apu/audio_system.h>
#include <rex/logging/log_category.h>

// free_frames_ is a std::atomic<int> member.
rex::apu::IAudioSystem* audio = REX_AUDIO();
if (!audio) {
  return;
}

auto stream = audio->OpenStream([this] { ++free_frames_; });
if (!stream) {
  REXLOG_WARN("no audio stream is available, {}", stream.error().message);
  return;
}

std::array<rex::f32, rex::apu::kAudioFrameSamples> samples{};
// Fill the samples here.
if (auto queued = audio->Submit(*stream, samples); !queued) {
  REXLOG_WARN("the frame was not queued, {}", queued.error().message);
}
```

The audio system calls the function that you pass to `OpenStream` each time it takes a frame from the stream. Use it to track when you can submit the next frame. The function must not wait or call the audio system.

`Submit` copies the frame and returns immediately. It returns an error when the queue of the stream is full. A new stream has an empty queue, and the `apu.max_queued_frames` setting determines how many frames it can hold. If the queue is empty, the stream is silent. Call `CloseStream` when you no longer need the stream.

At most eight streams can be open at the same time, including those of the game.

### Frame Format

A frame contains 256 samples for each of six channels, as `f32` values at 48000 Hz. All samples of one channel come before those of the next, in this order:

1. Front left
2. Front right
3. Center
4. Low frequency effects
5. Surround left
6. Surround right

### Audio Statistics

`GetStats` returns the number of open streams and queued frames, the average latency, and the number of underruns. An underrun occurs when a stream has no frame ready in time. `GetOutputChannels` returns the number of channels that the device plays, which is six or two.

## Game Audio {#guest-audio}

A game mixes its sound into frames and passes them to the Xbox 360 kernel. The SDK opens a stream for each source that the game registers, and calls the audio function of the game when the stream can take another frame. A game can register up to eight sources.

Most music and effects are stored in XMA, a compressed format that the console decodes in hardware. The SDK decodes it in software while the game runs.

To pause the sound of the game from your program, call `SetAudioPaused` on the runtime:

```cpp
#include <rex/kernel/title_runtime.h>

if (auto* runtime = REX_RUNTIME()) {
  runtime->SetAudioPaused(true);
}
```

The game receives no request for new sound until you call the function again with `false`. Streams that you open yourself continue to play.

See [Threads](../appendix/thread-list.md) for the threads that process audio.

## Writing an Audio Module

An audio module implements `rex::apu::IAudioDriver` from `rex/apu/audio_driver.h`, and its name starts with `rexapu-`. [Replace an SDK Module](../modules/creating-modules.md#replace-an-sdk-module) shows how to declare and select one.

The module implements three functions:

| Function | Purpose |
|---|---|
| `OpenDevice` | Opens the output device and starts it. The arguments are the number of channels, which is six or two, and a function that provides samples. Return the number of channels that the device plays. |
| `CloseDevice` | Stops the device. The function that provides samples must not be running when `CloseDevice` returns. |
| `IsDeviceLost` | Returns true when the device is no longer available. |

The SDK calls `OpenDevice` on the UI thread when the audio system starts. It makes all later calls, including those to `CloseDevice` and `IsDeviceLost`, on a thread of the audio system.

When the device needs samples, call the function that `OpenDevice` received and pass it a buffer and the number of channels. You can call it on a thread of your module or of the host API. It fills the whole buffer with `f32` samples at 48000 Hz. The channels are interleaved, in the order of the [frame format](#frame-format).

If the device does not open or is lost, the SDK continues without sound and tries to open it again about once per second.

## Troubleshooting

| Problem | Solution |
|---|---|
| There is no sound. | Check `apu.driver`, `apu.mute` and `apu.gain`. Find the line `SDL ... device '...' plays` in the log, which contains the device that the SDK uses. |
| The log contains `the audio device did not open`. | Connect or enable an output device. The SDK finds it without a restart. |
| The log contains `the APU failed to start, audio is disabled`. | The game runs without sound. The message contains the reason. |
| The sound stutters. | Increase `apu.max_queued_frames`. A longer queue adds latency. |
| `OpenStream` returns `all audio streams are open`. | Close a stream that you no longer need. |
