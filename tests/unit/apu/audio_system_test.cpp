/**
 * @file        tests/unit/apu/audio_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "body_failure.h"
#include "object_app.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>

#include "apu/mix.h"
#include "pull_device.h"
#include "temp_folder.h"
#include "ui/ui_harness.h"

namespace {

using Frame = std::array<rex::f32, rex::apu::kAudioFrameSamples>;
using Block = std::vector<rex::f32>;

constexpr rex::u32 kPeriodFrames = rex::apu::kAudioChannelSamples;

struct FakeDevice {
  std::atomic<bool> lost{false};
  std::atomic<bool> stereo_only{false};
  std::atomic<rex::u32> opens{0};
  std::atomic<rex::u32> closes{0};
  std::atomic<rex::u32> wanted{0};
  rex::test::PullDevice pull;
  std::mutex mutex;
  std::vector<Block> blocks;

  void Reset() {
    lost = false;
    stereo_only = false;
    opens = 0;
    closes = 0;
    wanted = 0;
    pull.Close();
    pull.SetPaused(false);
    pull.SetRequest(kPeriodFrames);
    std::lock_guard lock(mutex);
    blocks.clear();
  }

  size_t GetBlockCount() {
    std::lock_guard lock(mutex);
    return blocks.size();
  }

  std::vector<Block> Take() {
    std::lock_guard lock(mutex);
    return std::exchange(blocks, {});
  }
};

FakeDevice g_device;

class FakeDriver final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName("rexapu-fake"))
  REX_SERVES(rex::apu::IAudioDriver)

  rex::Result<rex::u32> OpenDevice(rex::u32 wanted, rex::apu::AudioFillCallback fill) override {
    ++g_device.opens;
    g_device.wanted = wanted;
    if (g_device.lost) {
      return rex::Err<rex::u32>(rex::ErrorCategory::kPlatform, "no device");
    }
    const rex::u32 channels = g_device.stereo_only ? 2u : wanted;
    g_device.pull.Open(std::move(fill), channels, [](std::span<const rex::f32> samples) {
      std::lock_guard lock(g_device.mutex);
      g_device.blocks.emplace_back(samples.begin(), samples.end());
    });
    return channels;
  }
  void CloseDevice() override {
    ++g_device.closes;
    g_device.pull.Close();
  }
  bool IsDeviceLost() const override { return g_device.lost; }
};

class FakeProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("fake"))

  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    return factory.Get<rex::IModuleManager>()->Register(driver_);
  }

 private:
  FakeDriver driver_;
};

/** A driver module whose Init fails, or that only counts its Init. */
class SecondDriver final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  explicit SecondDriver(rex::ModuleName name, bool fails) : name_(name), fails_(fails) {}

  const rex::ModuleName& GetName() const override { return name_; }
  REX_SERVES(rex::apu::IAudioDriver)

  rex::Result<void> Init() override {
    ++inits;
    if (fails_) {
      return rex::Err(rex::ErrorCategory::kPlatform, "no device");
    }
    return {};
  }
  rex::Result<rex::u32> OpenDevice(rex::u32 wanted, rex::apu::AudioFillCallback) override {
    ++opens;
    return wanted;
  }
  void CloseDevice() override { ++closes; }
  bool IsDeviceLost() const override { return false; }

  int inits = 0;
  std::atomic<int> opens{0};
  std::atomic<int> closes{0};

 private:
  rex::ModuleName name_;
  bool fails_;
};

class SecondProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("second"))

  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    auto* modules = factory.Get<rex::IModuleManager>();
    REX_TRY_VOID(modules->Register(broken));
    return modules->Register(spare);
  }

  SecondDriver broken{rex::ModuleName("rexapu-broken"), true};
  SecondDriver spare{rex::ModuleName("rexapu-spare"), false};
};

/** Looks the audio system up when the modules after it have disconnected, with the factory still
 * set. */
class RetireProbe final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("retire_probe"))

  void Disconnect() override {
    generation_at_disconnect = rex::detail::GetAppInterfaceGeneration();
    after_retire = REX_INTERFACE(rex::apu::IAudioSystem);
  }

  rex::apu::IAudioSystem* after_retire = nullptr;
  rex::u64 generation_at_disconnect = 0;
};

class AudioApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit AudioApp(std::vector<std::pair<std::string, std::string>> settings)
      : ObjectApp("audio_test"), settings_(std::move(settings)) {}

  std::function<void(rex::apu::IAudioSystem&)> body;
  rex::test::BodyFailure failure;
  bool windowed = false;
  RetireProbe probe;
  SecondProvider second;

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  bool Pump() { return RunFrame(); }

  int Finish() {
    const int code = Shutdown();
    failure.Report();
    return code;
  }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    const auto row = [](rex::IModule& module) {
      return rex::DeclaredModule{
          .name = module.GetName(), .is_required = true, .compiled_in = &module};
    };
    list.insert(list.begin(), row(probe));
    list.push_back(row(provider_));
    list.push_back(row(ui_provider_));
    list.push_back(row(second));
    for (const char* name : {"rexapu-fake", "rexapu-broken", "rexapu-spare"}) {
      list.push_back({.name = rex::ModuleName(name)});
    }
    if (windowed) {
      list.push_back({.name = rex::ModuleName("rexui-fake")});
    }
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& registry) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    if (windowed) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-fake"));
    }
    for (const auto& [name, value] : settings_) {
      REX_TRY_VOID(registry.SetText(rex::SettingLayer::kTitle, name, value));
    }
    return rex::Ok();
  }

  rex::Result<void> OnInit() override {
    try {
      if (body) {
        body(GetAudio());
      }
    } catch (...) {
      failure.Capture();
      return rex::Err(rex::ErrorCategory::kRuntime, "the test body threw");
    }
    return rex::Ok();
  }

 private:
  std::vector<std::pair<std::string, std::string>> settings_;
  rex::test::TempFolder folder_{"rex_audio_"};
  FakeProvider provider_;
  rex::test_ui::FakeUIProvider ui_provider_;
};

void Run(std::vector<std::pair<std::string, std::string>> settings,
         std::function<void(rex::apu::IAudioSystem&)> body) {
  g_device.Reset();
  AudioApp app(std::move(settings));
  app.body = std::move(body);
  const bool started = static_cast<bool>(app.Start());
  app.Finish();
  REQUIRE(started);
}

bool WaitFor(const std::function<bool()>& condition, int milliseconds = 3000) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
  while (std::chrono::steady_clock::now() < end) {
    if (condition()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  return condition();
}

Frame Constant(rex::f32 value) {
  Frame frame;
  frame.fill(value);
  return frame;
}

class Feeder {
 public:
  Feeder(rex::apu::IAudioSystem& audio, rex::apu::AudioStreamID stream, const Frame& frame)
      : thread_([this, &audio, stream, frame] {
          while (!stop_) {
            if (audio.GetStats().queued_frames < 3) {
              [[maybe_unused]] auto submitted = audio.SubmitFrame(stream, frame);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
          }
        }) {}

  ~Feeder() {
    stop_ = true;
    thread_.join();
  }

 private:
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

rex::f32 At(const Block& block, rex::u32 channels, rex::u32 channel, rex::u32 n) {
  return block[n * channels + channel];
}

rex::f32 Peak(const Block& block, rex::u32 channels, rex::u32 channel) {
  rex::f32 peak = 0;
  for (rex::u32 n = 0; n < rex::apu::kAudioChannelSamples; ++n) {
    peak = std::max(peak, std::fabs(At(block, channels, channel, n)));
  }
  return peak;
}

bool Near(rex::f32 value, rex::f32 expected, rex::f32 margin) {
  return std::fabs(value - expected) <= margin;
}

}  // namespace

REX_TEST_CASE("a stream is credited with no driver", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 2);
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    CHECK(WaitFor([&] { return played >= 12; }));
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("mute silences what reaches the device", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}, {"apu.mute", "true"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 12; }));
    const auto blocks = g_device.Take();
    for (size_t i = 2; i < blocks.size(); ++i) {
      for (rex::f32 sample : blocks[i]) {
        CHECK(sample == 0.0f);
      }
    }
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("gain and the surround levels scale what reaches the device", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"},
       {"apu.gain", "0.5"},
       {"apu.center_gain", "0.5"},
       {"apu.lfe_gain", "0"},
       {"apu.surround_gain", "2"}},
      [](rex::apu::IAudioSystem& audio) {
        auto stream = audio.OpenStream([] {});
        REQUIRE(stream);
        Feeder feeder(audio, *stream, Constant(0.2f));
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
        const auto blocks = g_device.Take();
        bool found = false;
        for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
          const Block& block = blocks[i];
          if (Peak(block, 6, 0) < 0.099f) {
            continue;
          }
          CHECK(Near(At(block, 6, 0, 100), 0.1f, 1e-4f));
          CHECK(Near(At(block, 6, 1, 100), 0.1f, 1e-4f));
          CHECK(Near(At(block, 6, 2, 100), 0.05f, 1e-4f));
          CHECK(Near(At(block, 6, 3, 100), 0.0f, 1e-6f));
          CHECK(Near(At(block, 6, 4, 100), 0.2f, 1e-4f));
          CHECK(Near(At(block, 6, 5, 100), 0.2f, 1e-4f));
          found = true;
          break;
        }
        CHECK(found);
        audio.CloseStream(*stream);
      });
}

REX_TEST_CASE("a stereo device gets a folded mix", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "rexapu-fake"}});
  g_device.stereo_only = true;
  app.body = [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 2);
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.2f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
    const auto blocks = g_device.Take();
    bool found = false;
    for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
      if (Peak(blocks[i], 2, 0) < 0.2f) {
        continue;
      }
      const rex::f32 expected = 0.2f * 2.41421356f * 0.58578644f;
      CHECK(Near(At(blocks[i], 2, 0, 100), expected, 1e-3f));
      CHECK(Near(At(blocks[i], 2, 1, 100), expected, 1e-3f));
      found = true;
      break;
    }
    CHECK(found);
    audio.CloseStream(*stream);
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("force_stereo folds the mix for a device that takes six channels", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}, {"apu.force_stereo", "true"}},
      [](rex::apu::IAudioSystem& audio) {
        CHECK(g_device.wanted == 2);
        CHECK(audio.GetOutputChannels() == 2);
        auto stream = audio.OpenStream([] {});
        REQUIRE(stream);
        Feeder feeder(audio, *stream, Constant(0.2f));
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 30; }));
        const auto blocks = g_device.Take();
        bool found = false;
        for (size_t i = blocks.size() / 2; i < blocks.size(); ++i) {
          REQUIRE(blocks[i].size() == static_cast<size_t>(2) * kPeriodFrames);
          if (Peak(blocks[i], 2, 0) < 0.2f) {
            continue;
          }
          const rex::f32 expected = 0.2f * 2.41421356f * 0.58578644f;
          CHECK(Near(At(blocks[i], 2, 0, 100), expected, 1e-3f));
          CHECK(Near(At(blocks[i], 2, 1, 100), expected, 1e-3f));
          found = true;
          break;
        }
        CHECK(found);
        audio.CloseStream(*stream);
      });
}

REX_TEST_CASE("mute ramps over one period and never steps", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([&audio, played = 0]() mutable {
      if (++played == 2) {
        [[maybe_unused]] auto muted = audio.GetSettings().mute.Set(true);
      }
    });
    REQUIRE(stream);
    for (rex::u32 i = 0; i < 4; ++i) {
      REQUIRE(audio.SubmitFrame(*stream, Constant(0.25f)));
    }
    std::vector<Block> blocks;
    size_t ramp = 0;
    REQUIRE(WaitFor([&] {
      std::ranges::move(g_device.Take(), std::back_inserter(blocks));
      const auto found = std::ranges::find_if(blocks, [](const Block& block) {
        return Peak(block, 6, 0) > 0.0f && At(block, 6, 0, 0) < 0.2495f;
      });
      ramp = static_cast<size_t>(found - blocks.begin());
      return ramp + 2 < blocks.size();
    }));
    const Block& block = blocks[ramp];
    const rex::f32 step = 0.25f / static_cast<rex::f32>(rex::apu::kAudioChannelSamples);
    CHECK(Near(At(block, 6, 0, 0), 0.25f - step, 1e-4f));
    for (rex::u32 n = 1; n < rex::apu::kAudioChannelSamples; ++n) {
      const rex::f32 delta = At(block, 6, 0, n - 1) - At(block, 6, 0, n);
      CHECK(delta >= -1e-6f);
      CHECK(delta <= step * 1.01f);
    }
    CHECK(Near(At(block, 6, 0, rex::apu::kAudioChannelSamples - 1), 0.0f, 1e-6f));
    for (size_t i = ramp + 1; i < blocks.size(); ++i) {
      CHECK(Peak(blocks[i], 6, 0) == 0.0f);
    }
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("an unfocused window mutes only when asked", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "rexapu-fake"}, {"apu.mute_unfocused", "true"}});
  app.windowed = true;
  static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  REQUIRE(app.Start());
  rex::apu::IAudioSystem& audio = app.GetAudio();
  auto stream = audio.OpenStream([] {});
  REQUIRE(stream);
  {
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 20; }));

    rex::test_ui::DeliverFocus(false);
    app.Pump();
    rex::u64 underruns = audio.GetStats().underruns;
    (void)g_device.Take();
    CHECK(WaitFor([&] {
      bool silent = false;
      for (const Block& block : g_device.Take()) {
        silent = silent || Peak(block, 6, 0) == 0.0f;
      }
      // A late feeder gives silent blocks too, which count as underruns.
      const rex::u64 previous_underruns = std::exchange(underruns, audio.GetStats().underruns);
      return silent && underruns == previous_underruns;
    }));

    rex::test_ui::DeliverFocus(true);
    app.Pump();
    bool full_level = false;
    CHECK(WaitFor([&] {
      for (const Block& block : g_device.Take()) {
        full_level = full_level || Near(Peak(block, 6, 0), 0.25f, 1e-4f);
      }
      return full_level;
    }));
  }
  audio.CloseStream(*stream);
  app.Finish();
}

REX_TEST_CASE("lost device keeps crediting", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK(audio.GetOutputChannels() == 6);
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return played >= 10; }));

    g_device.lost = true;
    REQUIRE(WaitFor([&] { return g_device.closes >= 1; }));
    CHECK(WaitFor([&] { return audio.GetOutputChannels() == 2; }));
    const int before = played;
    CHECK(WaitFor([&] { return played >= before + 20; }));

    g_device.lost = false;
    CHECK(WaitFor([&] { return audio.GetOutputChannels() == 6; }, 4000));
    (void)g_device.Take();
    CHECK(WaitFor([&] { return g_device.GetBlockCount() >= 5; }));
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("not finite silences at once", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}}, [](rex::apu::IAudioSystem& audio) {
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 3; }));
    (void)g_device.Take();

    Frame bad = Constant(0.25f);
    bad[700] = std::nanf("");
    REQUIRE(audio.SubmitFrame(*stream, bad));
    REQUIRE(WaitFor([&] { return played >= 1; }));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 5; }));
    for (const Block& block : g_device.Take()) {
      for (rex::f32 sample : block) {
        REQUIRE(std::isfinite(sample));
        CHECK(sample == 0.0f);
      }
    }

    Frame infinite = Constant(0.25f);
    infinite[3] = INFINITY;
    REQUIRE(audio.SubmitFrame(*stream, infinite));
    REQUIRE(WaitFor([&] { return played >= 2; }));
    REQUIRE(audio.SubmitFrame(*stream, Constant(0.25f)));
    REQUIRE(WaitFor([&] { return played >= 3; }));
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 6; }));
    bool audible = false;
    for (const Block& block : g_device.Take()) {
      for (rex::f32 sample : block) {
        REQUIRE(std::isfinite(sample));
      }
      audible = audible || Peak(block, 6, 0) > 0.2f;
    }
    CHECK(audible);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("peak guard after two periods", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"},
       {"apu.peak_mute_threshold", "0.5"},
       {"apu.max_queued_frames", "16"}},
      [](rex::apu::IAudioSystem& audio) {
        std::atomic<int> played{0};
        auto stream = audio.OpenStream([&played] { ++played; });
        REQUIRE(stream);
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 3; }));
        (void)g_device.Take();

        for (int i = 0; i < 8; ++i) {
          REQUIRE(audio.SubmitFrame(*stream, Constant(1.0f)));
        }
        for (int i = 0; i < 8; ++i) {
          REQUIRE(audio.SubmitFrame(*stream, Constant(0.25f)));
        }
        REQUIRE(WaitFor([&] { return played >= 16; }));
        REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 20; }));
        const auto blocks = g_device.Take();

        size_t k = 0;
        while (k < blocks.size() && Peak(blocks[k], 6, 0) < 0.5f) {
          ++k;
        }
        REQUIRE(k + 7 < blocks.size());
        CHECK(Peak(blocks[k], 6, 0) >= 0.99f);
        CHECK(At(blocks[k + 1], 6, 0, 0) > 0.9f);
        CHECK(Near(At(blocks[k + 1], 6, 0, rex::apu::kAudioChannelSamples - 1), 0.0f, 0.01f));
        for (size_t i = k + 2; i < k + 8; ++i) {
          CHECK(Peak(blocks[i], 6, 0) == 0.0f);
        }
        size_t q = k + 8;
        while (q < blocks.size() && Peak(blocks[q], 6, 0) == 0.0f) {
          ++q;
        }
        REQUIRE(q + 1 < blocks.size());
        CHECK(At(blocks[q], 6, 0, 0) < 0.01f);
        CHECK(Near(At(blocks[q], 6, 0, rex::apu::kAudioChannelSamples - 1), 0.25f, 0.01f));
        CHECK(Near(Peak(blocks[q + 1], 6, 0), 0.25f, 1e-4f));
        audio.CloseStream(*stream);
      });
}

REX_TEST_CASE("a single frame over the limit passes the guard", "[apu]") {
  rex::apu::StreamGuard guard;
  Frame loud;
  loud.fill(0.9f);
  guard.Apply(loud, 0.5);
  for (rex::f32 sample : loud) {
    REQUIRE(sample == 0.9f);
  }
}

REX_TEST_CASE("two frames in a row over the limit silence the guard", "[apu]") {
  rex::apu::StreamGuard guard;
  Frame first;
  first.fill(0.9f);
  guard.Apply(first, 0.5);
  Frame second;
  second.fill(0.9f);
  guard.Apply(second, 0.5);
  CHECK(second.front() == 0.9f);
  CHECK(second.back() < 0.01f);
  Frame third;
  third.fill(0.9f);
  guard.Apply(third, 0.5);
  for (rex::f32 sample : third) {
    REQUIRE(sample == 0.0f);
  }
}

REX_TEST_CASE("the guard recovers when a frame comes back under the limit", "[apu]") {
  rex::apu::StreamGuard guard;
  for (int i = 0; i < 3; ++i) {
    Frame loud;
    loud.fill(0.9f);
    guard.Apply(loud, 0.5);
  }
  Frame quiet;
  quiet.fill(0.25f);
  guard.Apply(quiet, 0.5);
  CHECK(quiet.front() == 0.0f);
  CHECK(Near(quiet[rex::apu::kAudioChannelSamples - 1], 0.25f, 0.01f));
  Frame next;
  next.fill(0.25f);
  guard.Apply(next, 0.5);
  for (rex::f32 sample : next) {
    REQUIRE(sample == 0.25f);
  }
}

REX_TEST_CASE("the guard ramps the gain across a frame", "[apu]") {
  rex::apu::StreamGuard guard;
  for (int i = 0; i < 2; ++i) {
    Frame loud;
    loud.fill(0.9f);
    guard.Apply(loud, 0.5);
    if (i == 1) {
      for (rex::u32 n = 1; n < rex::apu::kAudioChannelSamples; ++n) {
        REQUIRE(loud[n] < loud[n - 1]);
      }
    }
  }
}

REX_TEST_CASE("speaker channels known before launch", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}},
      [](rex::apu::IAudioSystem& audio) { CHECK(audio.GetOutputChannels() == 6); });
  g_device.Reset();
  g_device.stereo_only = true;
  AudioApp app({{"apu.driver", "rexapu-fake"}});
  app.body = [](rex::apu::IAudioSystem& audio) { CHECK(audio.GetOutputChannels() == 2); };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("API serves the audio system only while the app runs", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "none"}});
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == &app.GetAudio());
  app.Finish();
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == nullptr);
}

REX_TEST_CASE("API serves no audio system after its module disconnects", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "none"}});
  REQUIRE(app.Start());
  const rex::u64 generation = rex::detail::GetAppInterfaceGeneration();
  rex::apu::IAudioSystem* first = REX_INTERFACE(rex::apu::IAudioSystem);
  CHECK(first == &app.GetAudio());
  CHECK(REX_INTERFACE(rex::apu::IAudioSystem) == first);
  app.Finish();
  CHECK(app.probe.after_retire == nullptr);
  CHECK(app.probe.generation_at_disconnect > generation);
}

REX_TEST_CASE("the device gets exactly the samples it asks for", "[apu]") {
  Run({{"apu.driver", "rexapu-fake"}}, [](rex::apu::IAudioSystem& audio) {
    auto stream = audio.OpenStream([] {});
    REQUIRE(stream);
    g_device.pull.SetPaused(true);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    (void)g_device.Take();
    g_device.pull.SetRequest(480);
    for (rex::u32 i = 0; i < 6; ++i) {
      REQUIRE(audio.SubmitFrame(*stream, Constant(0.1f * static_cast<rex::f32>(i + 1))));
    }
    g_device.pull.SetPaused(false);
    REQUIRE(WaitFor([&] { return g_device.GetBlockCount() >= 4; }));
    const auto blocks = g_device.Take();
    std::vector<rex::f32> first;
    for (const Block& block : blocks) {
      CHECK(block.size() == static_cast<size_t>(480) * 6);
      for (rex::u32 n = 0; n < 480; ++n) {
        first.push_back(At(block, 6, 0, n));
      }
    }
    for (rex::u32 i = 0; i < 6; ++i) {
      for (rex::u32 n = 0; n < kPeriodFrames; ++n) {
        CHECK(Near(first[i * kPeriodFrames + n], 0.1f * static_cast<rex::f32>(i + 1), 1e-5f));
      }
    }
    CHECK(first[static_cast<size_t>(6) * kPeriodFrames] == 0.0f);
    audio.CloseStream(*stream);
  });
}

REX_TEST_CASE("streams are limited and queues are bounded", "[apu]") {
  Run({{"apu.driver", "none"}, {"apu.max_queued_frames", "4"}}, [](rex::apu::IAudioSystem& audio) {
    std::vector<rex::apu::AudioStreamID> streams;
    for (rex::u32 i = 0; i < rex::apu::IAudioSystem::kMaxStreams; ++i) {
      auto stream = audio.OpenStream([] {});
      REQUIRE(stream);
      streams.push_back(*stream);
    }
    CHECK_FALSE(audio.OpenStream([] {}));
    CHECK(audio.GetStats().open_streams == rex::apu::IAudioSystem::kMaxStreams);

    int refused = 0;
    for (int i = 0; i < 20; ++i) {
      if (!audio.SubmitFrame(streams[0], Constant(0.1f))) {
        ++refused;
      }
    }
    CHECK(refused > 0);

    audio.CloseStream(streams[0]);
    CHECK_FALSE(audio.SubmitFrame(streams[0], Constant(0.1f)));
    CHECK(audio.OpenStream([] {}));
    CHECK_FALSE(audio.SubmitFrame(rex::apu::AudioStreamID(99), Constant(0.1f)));
  });
}

REX_TEST_CASE("a closed stream gets no further callbacks", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    std::atomic<int> played{0};
    int after = 0;
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    {
      Feeder feeder(audio, *stream, Constant(0.1f));
      REQUIRE(WaitFor([&] { return played >= 3; }));
      audio.CloseStream(*stream);
      after = played;
    }
    CHECK(played == after);
  });
}

REX_TEST_CASE("a change of the driver setting waits for the next start", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    CHECK_FALSE(REX_SETTINGS().Find("apu.driver").value()->IsFrozen());
    REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, "apu.driver", "rexapu-fake"));
    CHECK(audio.GetSettings().driver.Get() == "none");
    CHECK(audio.GetSettings().driver.GetPendingValue() == "rexapu-fake");
    CHECK(REX_SETTINGS().Find("apu.driver").value()->IsRestartPending());
  });
}

REX_TEST_CASE("a driver setting locked by the app refuses a change", "[apu]") {
  Run({{"apu.driver", "none"}}, [](rex::apu::IAudioSystem& audio) {
    REQUIRE(audio.GetSettings().driver.Lock("none"));
    CHECK_FALSE(REX_SETTINGS().SetText("apu.driver", "rexapu-fake"));
    CHECK(audio.GetSettings().driver.GetPendingValue() == "none");
    CHECK_FALSE(audio.GetSettings().driver.IsRestartPending());
  });
}

REX_TEST_CASE("a driver that fails in Init fails the start with its name", "[apu]") {
  AudioApp app({{"apu.driver", "rexapu-broken"}});
  const rex::Result<void> started = app.Start();
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("rexapu-broken") != std::string::npos);
  CHECK(started.error().message.find("no device") != std::string::npos);
  app.Finish();
}

REX_TEST_CASE("the second name of apu.driver runs when the first fails", "[apu]") {
  AudioApp app({{"apu.driver", "rexapu-broken,rexapu-spare"}});
  REQUIRE(app.Start());
  CHECK(app.second.broken.inits == 1);
  CHECK(app.second.spare.inits == 1);
  app.Finish();
}

REX_TEST_CASE("a driver module changes while the program runs and streams stay open", "[apu]") {
  g_device.Reset();
  AudioApp app({{"apu.driver", "rexapu-fake"}});
  app.body = [&app](rex::apu::IAudioSystem& audio) {
    rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
    REQUIRE(modules);
    const rex::ModuleName fake("rexapu-fake");
    const rex::ModuleName spare("rexapu-spare");
    std::atomic<int> played{0};
    auto stream = audio.OpenStream([&played] { ++played; });
    REQUIRE(stream);
    Feeder feeder(audio, *stream, Constant(0.25f));
    REQUIRE(WaitFor([&] { return played >= 4; }));

    REQUIRE(modules->Unload(fake));
    CHECK(g_device.closes == 1);
    const int without_device = played;
    CHECK(WaitFor([&] { return played >= without_device + 4; }));

    REQUIRE(modules->Load(spare));
    CHECK(app.second.spare.opens == 1);
    REQUIRE(modules->Unload(spare));
    CHECK(app.second.spare.closes == 1);

    REQUIRE(modules->Load(fake));
    CHECK(g_device.opens == 2);
    const int with_device = played;
    CHECK(WaitFor([&] { return played >= with_device + 4; }));
    audio.CloseStream(*stream);
  };
  const bool started = static_cast<bool>(app.Start());
  app.Finish();
  REQUIRE(started);
}
