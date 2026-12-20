# Audio

An Xbox 360 game produces sound in two parts. It mixes its sound into frames of samples and passes each frame to the console through a render client, a callback that the console calls when it can take more audio. Compressed music and effects are in XMA, a format that the console decodes in the APU, its audio hardware.

The SDK splits this work the same way. The audio system mixes the streams of samples and plays them on the host through an audio driver. The kernel side, which runs inside the runtime, serves the render clients and decodes XMA.

## Audio System

`App::GetAudio()` returns the audio system as `IAudioSystem`, and the `rexapu` system library provides it. See [System Libraries](../app/modules.md#system-libraries) for what `rexapu` requires.

The audio system plays through the driver that `apu.driver` selects. The result depends on the `audio` field of the `AppSysRequirements` that `App::GetRequirements` returns. A `TitleApp` requires audio.

| Program | `apu.driver` names a driver | `apu.driver` is `none`, or no audio driver is available |
|---|---|---|
| Requires audio | Plays through the driver. | Startup fails. |
| Does not require audio | Loads no driver. The mixer runs on its own clock, no device opens and no sound plays. | The same. |

See [Driver Modules](../appendix/binaries-and-modules.md#driver-modules) for the audio driver module.

When the SDL3 driver opens a device, it logs one line at info level in the `apu` category. The line gives the SDL audio driver, the device name, the sample rate, the channel count and the buffer size in sample frames.

```
SDL <driver> device '<name>' plays <rate> Hz, <channels> channels, <frames> sample frames per buffer
```

### Streams and Frames

A client of the audio system opens a stream and submits frames to it. A frame is 256 samples on each of six channels at 48000 Hz, in this order:

1. Front left
2. Front right
3. Center
4. LFE, the low frequency effects channel for a subwoofer
5. Surround left
6. Surround right

At most eight streams can be open at the same time.

### Mix

The host audio device requests samples at its own pace. For each request the audio system mixes one period, which has the length of one frame.

- It takes the next frame from each open stream and adds them together. A stream with nothing queued adds silence and counts as an underrun.
- It applies `apu.gain`, and mutes the output when `apu.mute` is on, or when `apu.mute_unfocused` is on and the window has no focus.
- It mixes down to the channels of the device, six for a surround device and two for stereo. With `apu.force_stereo` on, the device opens with two channels and the mix always folds to stereo.
- On a surround device it scales the center, surround and LFE channels by `apu.center`, `apu.surround` and `apu.lfe`. The fold to stereo does not read the three settings.

`IAudioSystem::GetOutputChannels` returns the channel count of the open device, and 2 while no device is open.

Two guards protect the user from loud noise out of a broken stream.

- With `apu.peak_limit` above 0, a stream whose peak stays above the limit for two periods in a row fades to silence. It fades back in once a frame is under the limit.
- A frame with a sample that is not a finite number is silenced immediately.

`IAudioSystem::GetStats` returns the open streams, the queued frames, the underruns and the average latency from submit to the device.

## Guest Audio

The game reaches audio through kernel exports, which guest audio serves. Guest audio is the audio part of the runtime, and it stands in for the APU. `TitleRuntime::Launch` starts guest audio, with its XMA decoder and the `Audio Worker` thread, when it attaches the game to the systems. If guest audio fails to start, the runtime logs a warning and the game runs without audio. With no audio system in the app, every render client registration fails.

A game registers a render client with `XAudioRegisterRenderDriverClient`. Guest audio then opens a stream on the audio system for the client, and the `Audio Worker` thread calls the client's callback each time the stream can take another frame:

```mermaid
sequenceDiagram
    participant G as Game
    participant A as Guest audio
    participant W as Audio Worker
    participant S as IAudioSystem
    G->>A: Register render client
    A->>S: OpenStream
    A->>W: Wake once per free frame
    W->>G: Render callback
    G->>A: Submit frame
    A->>S: Submit
    S->>A: Frame taken by the mix
    A->>W: Wake
```

1. At registration, the stream can queue `apu.max_queued_frames` frames, so the worker calls the callback that many times.
2. In the callback, the game mixes a frame and submits it with `XAudioSubmitRenderDriverFrame`, and guest audio submits it to the stream.
3. Each time the mix takes a frame from the stream, one more frame is free, and the worker calls the callback again.

The worker is a kernel thread, so the callback runs as guest code like any other game thread. At most eight render clients can be registered.

## XMA Decoder

The XMA decoder of guest audio has 320 contexts. A context is a block in guest memory that holds the state of one XMA stream, which is its input buffers, its output buffer and its decode state. The decoder decodes the contexts with FFmpeg on the `XMA Decoder` thread.

A game reaches the decoder through the XMA kernel exports, or by writing the contexts and the APU registers, as it would on the console. `TitleRuntime::SetAudioPaused(true)` pauses the decoder and the `Audio Worker`, and `false` resumes them. While audio is paused the game gets no render callback. A program calls it when it pauses the game from outside.

## MMIO Block

Recompiled code reaches the APU registers through the MMIO block at `0x7FEA0000`. The XMA decoder attaches the block, as `MMIOBlock::kAPU`, when guest audio starts during `TitleRuntime::Launch`. See [MMIO Blocks](../runtime/memory.md#mmio-blocks).

## Threads

Guest audio runs on the `Audio Worker` and `XMA Decoder` threads, and the audio system has a mix thread. See [Thread List](../appendix/thread-list.md) for what each one does.

When the device is lost, the mix thread closes it, mixes on its timer, and tries to open the device again after about one second. See [Startup Order](../app/app-lifecycle.md#startup-order) for when the audio system starts and [Launch](../runtime/lifecycle.md#launch) for when guest audio starts.
