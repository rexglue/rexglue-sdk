/**
 * @file        tests/unit/apu/sdl3_audio_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <memory>
#include <numbers>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_hints.h>

#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/platform.h>
#include <rex/settings_registry.h>

#include "apu/audio_system.h"
#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"

namespace {

using namespace std::chrono_literals;

using Frame = std::array<rex::f32, rex::apu::kAudioFrameSamples>;

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexapu-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::apu::IAudioDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kAudio)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::apu::IAudioDriver>(
            static_cast<rex::apu::IAudioDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

/** Selects the SDL dummy audio driver, which plays to no device, for the life of the fixture. */
struct DummyFixture : Fixture {
  DummyFixture() { SDL_SetHintWithPriority(SDL_HINT_AUDIO_DRIVER, "dummy", SDL_HINT_OVERRIDE); }
  ~DummyFixture() { SDL_ResetHint(SDL_HINT_AUDIO_DRIVER); }
};

/** Forwards to a driver and counts the sample frames its device takes. */
class CountingDriver final : public rex::apu::IAudioDriver {
 public:
  explicit CountingDriver(rex::apu::IAudioDriver& driver) : driver_(driver) {}

  std::string_view GetName() const override { return driver_.GetName(); }
  rex::Result<void> Initialize(rex::IDriverContext& context) override {
    return driver_.Initialize(context);
  }
  void Shutdown() override { driver_.Shutdown(); }

  rex::Result<rex::u32> OpenDevice(rex::u32 channels, rex::apu::AudioFill fill) override {
    rex::Result<rex::u32> opened = driver_.OpenDevice(
        channels,
        [this, fill = std::move(fill)](std::span<rex::f32> samples, rex::u32 count) mutable {
          fill(samples, count);
          frames += samples.size() / count;
        });
    if (opened) {
      ++opens;
    }
    return opened;
  }
  void CloseDevice() override { driver_.CloseDevice(); }
  bool IsDeviceLost() const override { return driver_.IsDeviceLost(); }

  std::atomic<rex::u64> frames{0};
  std::atomic<rex::u32> opens{0};

 private:
  rex::apu::IAudioDriver& driver_;
};

/** Makes frames of a 440 Hz sine at a low level on the front left and front right channels. */
class Tone {
 public:
  Frame Next() {
    Frame frame{};
    constexpr rex::f64 kStep = 2.0 * std::numbers::pi * 440.0 / rex::apu::kAudioSampleRate;
    for (rex::u32 n = 0; n < rex::apu::kAudioChannelSamples; ++n) {
      const rex::f32 sample = static_cast<rex::f32>(0.1 * std::sin(phase_));
      frame[n] = sample;
      frame[rex::apu::kAudioChannelSamples + n] = sample;
      phase_ = std::fmod(phase_ + kStep, 2.0 * std::numbers::pi);
    }
    return frame;
  }

 private:
  rex::f64 phase_ = 0.0;
};

/** Fills a stream's queue with tone frames before it returns and keeps it full until destroyed. */
class ToneFeeder {
 public:
  ToneFeeder(rex::apu::IAudioSystem& audio, rex::apu::AudioStreamID stream) : frame_(tone_.Next()) {
    while (audio.Submit(stream, frame_)) {
      frame_ = tone_.Next();
    }
    thread_ = std::thread([this, &audio, stream] {
      while (!stop_) {
        if (audio.Submit(stream, frame_)) {
          frame_ = tone_.Next();
        } else {
          std::this_thread::sleep_for(1ms);
        }
      }
    });
  }

  ~ToneFeeder() {
    stop_ = true;
    thread_.join();
  }

 private:
  Tone tone_;
  Frame frame_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

/** Ends the test when no output device opens. A phone always has one, so there it fails. */
void NoDevice(const std::string& why) {
#if REX_PLATFORM_ANDROID
  FAIL(why);
#else
  SKIP(why);
#endif
}

}  // namespace

REX_TEST_CASE_METHOD(DummyFixture, "sdl3 opens 2 or 6 channels", "[apu][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  CHECK(driver->GetDeviceChannels() == 0);
  std::atomic<int> pulls{0};
  std::atomic<bool> aligned{true};
  auto channels = driver->OpenDevice(6, [&](std::span<rex::f32> samples, rex::u32 count) {
    if (samples.empty() || samples.size() % count != 0) {
      aligned = false;
    }
    std::ranges::fill(samples, 0.0f);
    ++pulls;
  });
  REQUIRE(channels.has_value());
  CHECK((*channels == 2 || *channels == 6));
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (pulls < 5 && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  CHECK(pulls >= 5);
  CHECK(aligned);
  CHECK(driver->GetDeviceChannels() > 0);
  driver->CloseDevice();
  CHECK(driver->GetDeviceChannels() == 0);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 plays a tone on the default output device", "[apu][sdl3]") {
  SDL_ResetHint(SDL_HINT_AUDIO_DRIVER);
  auto sdl = Create();
  REQUIRE(sdl);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  if (const rex::Result<void> initialized = sdl->Initialize(context); !initialized) {
    NoDevice("SDL audio did not start, " + initialized.error().message);
  }
  CountingDriver driver(*sdl);
  rex::apu::AudioSystem audio;
  REQUIRE(audio.Start(&driver).has_value());
  if (driver.opens == 0) {
    audio.Stop();
    sdl->Shutdown();
    NoDevice("the default output device did not open");
  }

  const char* driver_name = SDL_GetCurrentAudioDriver();
  REQUIRE(driver_name);
  const std::string backend = driver_name;
  SDL_AudioSpec format = {};
  int buffer_frames = 0;
  REQUIRE(SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &format, &buffer_frames));
  CHECK(format.freq > 0);
  CHECK(format.channels > 0);
  const char* name = SDL_GetAudioDeviceName(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK);
  REQUIRE(name);
  const std::string device_name = name;
#if REX_PLATFORM_ANDROID
  CHECK(backend != "dummy");
#endif

  // AAudio pulls several buffers back to back after the device starts, more than the stream queue
  // holds. The measurement starts once the device has played half a second.
  const auto settle_end = std::chrono::steady_clock::now() + 3s;
  while (driver.frames < rex::apu::kAudioSampleRate / 2 &&
         std::chrono::steady_clock::now() < settle_end) {
    std::this_thread::sleep_for(5ms);
  }
  REQUIRE(driver.frames >= rex::apu::kAudioSampleRate / 2);

  std::atomic<rex::u64> played{0};
  const rex::Result<rex::apu::AudioStreamID> stream = audio.OpenStream([&played] { ++played; });
  REQUIRE(stream.has_value());
  std::chrono::steady_clock::duration elapsed{};
  rex::apu::AudioStats stats;
  rex::u64 frames = 0;
  rex::u64 underruns = 0;
  {
    ToneFeeder feeder(audio, *stream);
    const rex::u64 underruns_before = audio.GetStats().underruns;
    const rex::u64 frames_before = driver.frames;
    const auto start = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(2s);
    elapsed = std::chrono::steady_clock::now() - start;
    stats = audio.GetStats();
    frames = driver.frames - frames_before;
    underruns = stats.underruns - underruns_before;
  }
  audio.CloseStream(*stream);
  audio.Stop();
  sdl->Shutdown();

  const rex::f64 seconds = std::chrono::duration<rex::f64>(elapsed).count();
  const rex::f64 expected = seconds * rex::apu::kAudioSampleRate;
  REXLOG_INFO("tone on SDL {} device '{}': {} Hz, {} channels, {} frames per buffer", backend,
              device_name, format.freq, format.channels, buffer_frames);
  REXLOG_INFO("tone played {} frames in {:.3f} s, {} periods mixed, {} underruns, {} us latency",
              frames, seconds, played.load(), underruns, stats.latency_us);
  CHECK(static_cast<rex::f64>(frames) >= expected * 0.9);
  CHECK(static_cast<rex::f64>(frames) <= expected * 1.1);
  CHECK(played > 0);
  CHECK(underruns == 0);
}
