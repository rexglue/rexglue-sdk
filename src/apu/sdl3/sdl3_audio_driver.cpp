#include "apu/sdl3/sdl3_audio_driver.h"

#include <algorithm>
#include <format>
#include <string_view>

#include <SDL3/SDL.h>

#include <rex/apu/audio_driver.h>
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>

namespace rex::apu::sdl3 {

namespace {

void SDLCALL OnPull(void* userdata, SDL_AudioStream* stream, int additional_amount, int) {
  static_cast<SDL3AudioDriver*>(userdata)->Pull(stream, additional_amount);
}

}  // namespace

Result<void> SDL3AudioDriver::Connect(IInterfaceFactory& factory) {
  ui_thread_ = factory.Get<IUIThread>();
  rex::memory::SetTagName(rex::apu::kAPUMemoryTag, "APU");
  for (const char* name : {"audio_frame_latency_us", "buffer_queue_depth"}) {
    if (auto counter = rex::platform::RegisterCounter(name); !counter) {
      REXAPU_WARN("{}", counter.error().message);
    }
  }
  return Ok();
}

void SDL3AudioDriver::Disconnect() {
  ui_thread_ = nullptr;
}

Result<void> SDL3AudioDriver::Init() {
  Result<void> result = Ok();
  const bool ran = ui_thread_->RunSynchronous([&result] {
    SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
      result = Err(ErrorCategory::kPlatform,
                   std::format("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError()));
    }
  });
  if (!ran) {
    return Err(ErrorCategory::kRuntime, "the UI system stopped");
  }
  started_ = result.has_value();
  return result;
}

void SDL3AudioDriver::Shutdown() {
  CloseDevice();
  if (started_) {
    if (!ui_thread_->RunSynchronous([] { SDL_QuitSubSystem(SDL_INIT_AUDIO); })) {
      REXAPU_WARN("SDL audio was not stopped, the UI system stopped");
    }
    started_ = false;
  }
}

Result<u32> SDL3AudioDriver::OpenDevice(u32 channels, AudioFillCallback fill) {
  CloseDevice();
  fill_ = std::move(fill);
  if (channels > 2) {
    const char* current = SDL_GetCurrentAudioDriver();
    SDL_AudioSpec playback = {};
    if (current && std::string_view(current) == "coreaudio" &&
        SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &playback, nullptr) &&
        playback.channels <= 2) {
      channels = 2;
    }
  }
  SDL_AudioSpec spec = {};
  spec.freq = static_cast<int>(kAudioSampleRate);
  spec.format = SDL_AUDIO_F32;
  spec.channels = static_cast<int>(channels);
  channels_ = channels;
  stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &OnPull, this);
  if (!stream_) {
    channels_ = 0;
    return Err<u32>(ErrorCategory::kPlatform,
                    std::format("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError()));
  }
  SDL_AudioSpec device = {};
  if (SDL_GetAudioDeviceFormat(SDL_GetAudioStreamDevice(stream_), &device, nullptr) &&
      device.channels <= 2 && channels > 2) {
    SDL_DestroyAudioStream(stream_);
    spec.channels = 2;
    channels_ = 2;
    stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, &OnPull, this);
    if (!stream_) {
      channels_ = 0;
      return Err<u32>(ErrorCategory::kPlatform,
                      std::format("SDL_OpenAudioDeviceStream() stereo failed: {}", SDL_GetError()));
    }
  }
  if (!SDL_ResumeAudioStreamDevice(stream_)) {
    const std::string why = SDL_GetError();
    CloseDevice();
    return Err<u32>(ErrorCategory::kPlatform,
                    std::format("SDL_ResumeAudioStreamDevice() failed: {}", why));
  }
  const SDL_AudioDeviceID opened = SDL_GetAudioStreamDevice(stream_);
  const char* backend = SDL_GetCurrentAudioDriver();
  const char* name = SDL_GetAudioDeviceName(opened);
  SDL_AudioSpec format = {};
  int buffer_frames = 0;
  if (SDL_GetAudioDeviceFormat(opened, &format, &buffer_frames)) {
    REXAPU_INFO("SDL {} device '{}' plays {} Hz, {} channels, {} sample frames per buffer",
                backend ? backend : "", name ? name : "", format.freq, format.channels,
                buffer_frames);
  }
  return channels_;
}

void SDL3AudioDriver::CloseDevice() {
  if (stream_) {
    SDL_DestroyAudioStream(stream_);
    stream_ = nullptr;
  }
  channels_ = 0;
  fill_ = nullptr;
}

bool SDL3AudioDriver::IsDeviceLost() const {
  return stream_ && SDL_GetAudioStreamDevice(stream_) == 0;
}

void SDL3AudioDriver::Pull(SDL_AudioStream* stream, int additional_amount) {
  const u32 samples = static_cast<u32>(std::max(additional_amount, 0)) / sizeof(f32);
  const u32 count = samples - samples % channels_;
  if (count == 0 || !fill_) {
    return;
  }
  scratch_.resize(count);
  fill_(std::span<f32>(scratch_.data(), count), channels_);
  SDL_PutAudioStreamData(stream, scratch_.data(), static_cast<int>(count * sizeof(f32)));
}

}  // namespace rex::apu::sdl3

REX_DECLARE_MODULE(rex::apu::sdl3::SDL3AudioDriver)
