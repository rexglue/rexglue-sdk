/**
 * @file        tests/unit/app/reload_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <rex/apu/audio_driver.h>
#include <rex/app/app.h>
#include <rex/app/title_app.h>
#include <rex/cli.h>
#include <rex/exit_code.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include <rex/ui/ui_system.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/logger.h>
#include <rex/path_settings.h>
#include <rex/platform/thread.h>
#include <rex/ppc/image.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "app/lifecycle.h"
#include "file_text.h"
#include "kernel/title_entries.h"
#include "kernel/title_fakes.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "modules/reload_service.h"
#include "temp_folder.h"
#include "ui/ui_harness.h"

namespace {

constexpr const char* kKernelSetting = "kernel.headless";
constexpr const char* kAboveSetting = "reloadabove.level";

class CoreCounter final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_title_counter"))

  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    ++connects;
    return rex::Ok();
  }
  void Disconnect() override { ++disconnects; }

  int connects = 0;
  int disconnects = 0;
};

CoreCounter g_counter;

struct Record {
  int runs = 0;
  int reload_until = 2;
  std::filesystem::path root;
  std::vector<rex::u64> threads;
  std::vector<std::set<std::string>> names;
  std::vector<std::string> kernel_value;
  std::vector<std::string> above_value;
  std::vector<int> counter_connects;
  std::vector<std::string> steps;
  bool change_driver = false;
  std::vector<std::string> audio_driver;
  std::vector<bool> count_audio_runs;
};

Record g_record;

/** Records when it shuts down. Added last, it is the first module above core to shut down. */
class LastProbe final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_last_probe"))

  void Shutdown() override { g_record.steps.push_back(std::format("module shutdown {}", run)); }

  int run = 0;
};

/** Records the title unloads and the shutdown of one run. */
class EventsProbe final : public rex::Module, public rex::kernel::TitleEvents {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_events"))
  REX_SERVES(rex::kernel::ITitleEvents)

  void OnTitleUnload(rex::kernel::TitleRuntime&, rex::kernel::TitleUnloadReason reason) override {
    g_record.steps.push_back(
        std::format("events unload {} {}", rex::kernel::GetTitleUnloadReasonName(reason), run));
  }

  void Shutdown() override { g_record.steps.push_back(std::format("events shutdown {}", run)); }

  int run = 0;
};

class AboveSettings final : public rex::SettingOwner {
 public:
  REX_SETTING(rex::i32, level, 1, "A value a reload keeps");

  AboveSettings() : SettingOwner("reloadabove") {}
};

/** Registers a setting owner while it is connected. */
class AboveModule final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_above"))

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    registry_ = factory.Get<rex::ISettingsRegistry>();
    return registry_->Register(settings_);
  }
  void Disconnect() override { registry_->Unregister(settings_); }

 private:
  AboveSettings settings_;
  rex::ISettingsRegistry* registry_ = nullptr;
};

class ReloadTitleApp final : public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  ReloadTitleApp(rex::kernel::RecompiledModule& code, int run)
      : ObjectApp("title_reload", code), run_(run) {
    last_probe_.run = run;
    events_.run = run;
  }

  ReloadTitleApp(std::span<rex::kernel::RecompiledModule* const> variants, int run)
      : ObjectApp("title_reload", variants), run_(run) {
    last_probe_.run = run;
    events_.run = run;
  }

  rex::Result<void> AddLastProbe() {
    rex::IModuleManager* modules = GetPrivateInterfaceFactory().Get<rex::IModuleManager>();
    REX_TRY_VOID(modules->Register(last_probe_));
    return modules->Load(last_probe_.GetName());
  }

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::span<const std::string>{})); }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = g_counter.GetName(),
                    .is_required = true,
                    .keep_on_reload = true,
                    .compiled_in = &g_counter});
    rex::test::AddCountingModules(list, provider_);
    for (rex::IModule* module :
         {static_cast<rex::IModule*>(&above_), static_cast<rex::IModule*>(&events_)}) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    const std::filesystem::path& folder = g_record.root;
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(
        settings.SetText(rex::SettingLayer::kTitle, "title.game_root", (folder / "game").string()));
    REX_TRY_VOID(
        settings.SetText(rex::SettingLayer::kTitle, "app.user_root", (folder / "user").string()));
    REX_TRY_VOID(
        settings.SetText(rex::SettingLayer::kTitle, "app.cache_root", (folder / "cache").string()));
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-count"));
    REX_TRY_VOID(
        GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "rexhid-count"));
    if (GetAudio().GetSettings().driver.GetLayer() <= rex::SettingLayer::kTitle) {
      REX_TRY_VOID(
          GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexapu-count"));
    }
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "rexgpu-count");
  }

  void OnTitleUnload(rex::kernel::TitleRuntime&) override {
    g_record.steps.push_back(std::format("title unload {}", run_));
  }

 private:
  int run_;
  LastProbe last_probe_;
  AboveModule above_;
  EventsProbe events_;
  rex::test::CountingProvider provider_;
};

std::set<std::string> SettingNames() {
  std::set<std::string> names;
  for (const rex::SettingBase* setting : REX_SETTINGS().Enumerate()) {
    names.insert(setting->GetName());
  }
  return names;
}

int TitleEntry(const rex::CLIArgList&) {
  rex::test::g_entry.Reset();
  rex::test::g_counts.Reset();
  static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  const int run = ++g_record.runs;
  ReloadTitleApp app(code, run);
  auto started = app.Start();
  CHECK(started);
  if (!started) {
    return app.Shutdown();
  }
  g_record.threads.push_back(rex::platform::detail::GetThreadCount());
  g_record.names.push_back(SettingNames());
  g_record.counter_connects.push_back(g_counter.connects);
  if (run == 1) {
    CHECK(REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, kKernelSetting, "true"));
    CHECK(REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, kAboveSetting, "9"));
  }
  if (g_record.change_driver) {
    g_record.audio_driver.push_back(app.GetAudio().GetSettings().driver.Get());
    g_record.count_audio_runs.push_back(
        REX_INTERFACE(rex::IModuleManager)
            ->GetInterface<rex::apu::IAudioDriver>(rex::ModuleName("rexapu-count")) != nullptr);
    if (run == 1) {
      CHECK(REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, "apu.driver", "none"));
      CHECK(app.GetAudio().GetSettings().driver.Get() == "rexapu-count");
    }
  }
  auto above = REX_SETTINGS().Find(kAboveSetting);
  CHECK(above);
  g_record.above_value.push_back(above ? (*above)->GetText() : std::string("missing"));
  auto found = REX_SETTINGS().Find(kKernelSetting);
  CHECK(found);
  g_record.kernel_value.push_back(found ? (*found)->GetText() : std::string("missing"));
  CHECK(app.LaunchTitle());
  CHECK(app.AddLastProbe());
  CHECK(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  if (run <= g_record.reload_until) {
    rex::app::RequestReload();
  } else {
    rex::app::RequestShutdown(0);
  }
  app.Run();
  return app.Shutdown();
}

struct ReloadFixture {
  ReloadFixture() {
    g_record = {};
    g_counter.connects = 0;
    g_counter.disconnects = 0;
    rex::test::ResetTitleSettings();
    rex::test::WriteTitle(folder.path / "game");
    g_record.root = folder.path;
  }

  rex::test::TempFolder folder{"rex_title_reload_"};
};

std::vector<std::filesystem::path> LogFiles(const std::filesystem::path& root) {
  std::vector<std::filesystem::path> files;
  std::error_code error;
  if (!std::filesystem::exists(root / "logs", error)) {
    return files;
  }
  for (const auto& entry : std::filesystem::directory_iterator(root / "logs")) {
    files.push_back(entry.path());
  }
  return files;
}

}  // namespace

REX_TEST_CASE_METHOD(ReloadFixture, "a reload starts the driver a setting changed to",
                     "[app][reload]") {
  g_record.change_driver = true;
  const int code = rex::app::detail::RunEntry(
      &TitleEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_record.audio_driver == std::vector<std::string>{"rexapu-count", "none", "none"});
  CHECK(g_record.count_audio_runs == std::vector<bool>{true, false, false});
}

REX_TEST_CASE_METHOD(ReloadFixture, "a title app reloads to core twice", "[app][reload]") {
  const int code = rex::app::detail::RunEntry(
      &TitleEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  REQUIRE(g_record.runs == 3);
  REQUIRE(g_record.threads.size() == 3);

  CHECK(g_record.threads[1] == g_record.threads[0]);
  CHECK(g_record.threads[2] == g_record.threads[0]);
  CHECK(g_record.names[1] == g_record.names[0]);
  CHECK(g_record.names[2] == g_record.names[0]);

  CHECK(g_record.kernel_value == std::vector<std::string>{"true", "true", "true"});
  CHECK(g_record.above_value == std::vector<std::string>{"9", "9", "9"});
  CHECK(g_record.counter_connects == std::vector<int>{1, 1, 1});
  CHECK(g_counter.connects == 1);
  CHECK(g_counter.disconnects == 1);

  const auto unload = std::ranges::find(g_record.steps, "title unload 1");
  const auto module_stop = std::ranges::find(g_record.steps, "module shutdown 1");
  REQUIRE(unload != g_record.steps.end());
  REQUIRE(module_stop != g_record.steps.end());
  CHECK(unload < module_stop);

  const auto events_unload = std::ranges::find(g_record.steps, "events unload reload 1");
  const auto events_stop = std::ranges::find(g_record.steps, "events shutdown 1");
  REQUIRE(events_unload != g_record.steps.end());
  REQUIRE(events_stop != g_record.steps.end());
  CHECK(events_unload < events_stop);
  CHECK(std::ranges::count(g_record.steps, "events unload reload 2") == 1);
  CHECK(std::ranges::count(g_record.steps, "events unload app_stop 3") == 1);

  CHECK(LogFiles(folder.path).size() == 1);

  g_record.reload_until = 0;
  rex::app::detail::RunEntry(&TitleEntry, rex::CLIArgList::Parse(std::span<const std::string>{}),
                             {});
  REQUIRE(g_record.kernel_value.size() == 4);
  CHECK(g_record.kernel_value[3] == "false");
  CHECK(g_record.above_value[3] == "1");
}

namespace {

constexpr rex::u32 kAlphaAddress = 0x82000100;
constexpr rex::u32 kBetaAddress = 0x82000200;

rex::ppc::NamedAddress g_variant_address{0, "kVariantAddress"};
rex::ppc::NamedAddress* const kVariantAddresses[] = {&g_variant_address};

struct VariantRuns {
  int runs = 0;
  std::vector<std::string> attached;
  std::vector<std::filesystem::path> game_roots;
  std::vector<std::string> launches;
  std::vector<rex::u32> running_addresses;
  std::vector<rex::u32> stopped_addresses;
  std::string guard;
};

VariantRuns g_variant;

std::array<rex::u8, 0x14> DigestOf(rex::u8 byte) {
  std::array<rex::u8, 0x14> digest{};
  digest.fill(byte);
  return digest;
}

/** Records the variant of each attach. */
class VariantCode final : public rex::kernel::RecompiledModule {
 public:
  VariantCode(std::string_view name, const char* variant, rex::u8 digest, const rex::u32& address)
      : RecompiledModule(name, MakeImage(variant, digest, address)) {}

  rex::Result<void> AttachTitle(rex::kernel::TitleRuntime&) override {
    g_variant.attached.emplace_back(GetImage().variant);
    return rex::Ok();
  }

 private:
  static rex::ppc::PPCImage MakeImage(const char* variant, rex::u8 digest,
                                      const rex::u32& address) {
    rex::ppc::PPCImage image =
        rex::test::MakeTitleImage(rex::test::kDelayingEntry, DigestOf(digest));
    image.variant = variant;
    image.addresses = kVariantAddresses;
    image.address_values = &address;
    image.address_count = 1;
    return image;
  }
};

std::span<rex::kernel::RecompiledModule* const> Variants() {
  static VariantCode alpha("reload_alpha", "alpha", 0x11, kAlphaAddress);
  static VariantCode beta("reload_beta", "beta", 0x22, kBetaAddress);
  static const std::array<rex::kernel::RecompiledModule*, 2> kModules{&alpha, &beta};
  return kModules;
}

std::filesystem::path BetaRoot() {
  return g_record.root / "game_beta";
}

int VariantEntry(const rex::CLIArgList&) {
  rex::test::g_entry.Reset();
  rex::test::g_counts.Reset();
  static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  const int run = ++g_variant.runs;
  ReloadTitleApp app(Variants(), run);
  auto started = app.Start();
  CHECK(started);
  if (!started) {
    return app.Shutdown();
  }
  g_variant.game_roots.push_back(app.GetTitleRuntime().GetTitlePaths().game_root.Get());
  const auto launched = app.LaunchTitle();
  g_variant.launches.push_back(launched ? std::string("ok") : launched.error().message);
  if (launched) {
    CHECK(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  }
  g_variant.running_addresses.push_back(g_variant_address.value.load());
  if (run == 1) {
    app.UnloadTitle();
    CHECK(REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, "title.game_root",
                                 BetaRoot().string()));
    const auto other = app.GetTitleRuntime().Load();
    CHECK_FALSE(other);
    g_variant.guard = other ? std::string() : other.error().message;
    rex::app::RequestReload();
  } else {
    rex::app::RequestShutdown(0);
  }
  app.Run();
  const int code = app.Shutdown();
  g_variant.stopped_addresses.push_back(g_variant_address.value.load());
  return code;
}

}  // namespace

REX_TEST_CASE_METHOD(ReloadFixture, "a reload selects another variant", "[app][reload]") {
  g_variant = {};
  rex::test::WriteTitle(folder.path / "game", DigestOf(0x11));
  rex::test::WriteTitle(BetaRoot(), DigestOf(0x22));
  const int code = rex::app::detail::RunEntry(
      &VariantEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  REQUIRE(g_variant.runs == 2);
  CHECK(g_variant.game_roots ==
        std::vector<std::filesystem::path>{folder.path / "game", BetaRoot()});
  CHECK(g_variant.launches == std::vector<std::string>{"ok", "ok"});
  CHECK(g_variant.attached == std::vector<std::string>{"alpha", "beta"});
  CHECK(g_variant.running_addresses == std::vector<rex::u32>{kAlphaAddress, kBetaAddress});
  CHECK(g_variant.stopped_addresses == std::vector<rex::u32>{0, 0});
  CHECK(g_variant.guard.contains(
      "variant beta cannot load, variant alpha was selected earlier in this run, request a "
      "reload to switch"));
}

namespace {

std::atomic<bool> g_sync_arm{false};
std::atomic<bool> g_sync_entered{false};
std::atomic<bool> g_sync_served{false};

/** A graphics driver whose present thread waits on the UI thread once. */
class SyncGraphics final : public rex::Module, public rex::gpu::IXenosGraphicsDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName("rexgpu-count"))
  REX_SERVES(rex::gpu::IGraphicsDriver)

  rex::Result<void> AttachTitle(const rex::TitleInfo&, rex::IPhysicalMemory&,
                                rex::IPhysicalWriteWatch&, rex::IGuestInterrupts&) override {
    return {};
  }
  void DetachTitle() override {}
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    if (g_sync_arm.exchange(false)) {
      g_sync_entered = true;
      if (auto* ui = REX_INTERFACE(rex::ui::IUISystem)) {
        (void)ui->RunSynchronous([] { g_sync_served = true; });
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return false; }
  void EndPresent() override {}
  void RenderOverlays(ImDrawData&) override {}
  void InitializeRingBuffer(rex::u32, rex::u32) override {}
  void EnableReadPointerWriteBack(rex::u32, rex::u32) override {}
  rex::u32 ReadRegister(rex::u32) override { return 0; }
  void WriteRegister(rex::u32, rex::u32) override {}
};

class SyncProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("sync_drivers"))

  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    auto* modules = factory.Get<rex::IModuleManager>();
    REX_TRY_VOID(modules->Register(ui_));
    REX_TRY_VOID(modules->Register(input_));
    REX_TRY_VOID(modules->Register(audio_));
    return modules->Register(graphics_);
  }

 private:
  rex::test::CountingAudio audio_;
  rex::test::CountingInput input_;
  rex::test_ui::FakeUIDriver ui_{rex::ModuleName("rexui-count")};
  SyncGraphics graphics_;
};

class SyncApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  SyncApp() : ObjectApp("sync_stop") {}

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::span<const std::string>{})); }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = provider_.GetName(), .is_required = true, .compiled_in = &provider_});
    for (const char* name : {"rexui-count", "rexhid-count", "rexapu-count", "rexgpu-count"}) {
      list.push_back({.name = rex::ModuleName(name)});
    }
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-count"));
    REX_TRY_VOID(
        GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "rexhid-count"));
    REX_TRY_VOID(
        GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexapu-count"));
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "rexgpu-count");
  }

 private:
  rex::test::TempFolder folder_{"rex_sync_stop_"};
  SyncProvider provider_;
};

}  // namespace

REX_TEST_CASE("Stop serves the UI thread while the present thread waits on it", "[app][reload]") {
  static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  g_sync_arm = false;
  g_sync_entered = false;
  g_sync_served = false;
  SyncApp app;
  REQUIRE(app.Start());
  g_sync_arm = true;
  REQUIRE(rex::test::WaitFor([] { return g_sync_entered.load(); }));
  std::jthread watchdog([](const std::stop_token& stop) {
    std::mutex mutex;
    std::condition_variable_any wake;
    std::unique_lock lock(mutex);
    if (!wake.wait_for(lock, stop, std::chrono::seconds(30), [] { return false; }) &&
        !stop.stop_requested()) {
      std::fputs("Shutdown did not return in time\n", stderr);
      std::abort();
    }
  });
  CHECK(app.Shutdown() == 0);
  watchdog.request_stop();
  CHECK(g_sync_served);
}

namespace {

struct HoldRecord {
  std::vector<int> connects;
  std::vector<int> destroyed;
};

HoldRecord g_hold;

/** Holds an object of a library above core until the app is destroyed. */
class HoldApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  HoldApp() : ObjectApp("hold_reload") {}

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = rex::ModuleName("rexmodule-test-reload"), .is_required = true});
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    return root.SetText(rex::SettingLayer::kTitle, folder_.path.string());
  }

  rex::Result<void> OnInit() override {
    auto* service = REX_INTERFACE(rex::test::IReloadService);
    if (!service) {
      return rex::Err(rex::ErrorCategory::kRuntime, "the reload module is not served");
    }
    g_hold.connects.push_back(service->GetConnectCount());
    g_hold.destroyed.push_back(service->GetDestroyedCount());
    held_ = service->MakeObject();
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_hold_reload_"};
  std::unique_ptr<rex::test::IReloadObject> held_;
};

int HoldEntry(const rex::CLIArgList&) {
  HoldApp app;
  const bool first = g_hold.connects.empty();
  const bool started = app.Init(rex::CLIArgList::Parse(std::span<const std::string>{})).has_value();
  CHECK(started);
  if (started && first) {
    rex::app::RequestReload();
  }
  return app.Shutdown();
}

}  // namespace

REX_TEST_CASE("a member that holds an object of a library above core is destroyed after a reload",
              "[app][reload]") {
  g_hold = {};
  const int code = rex::app::detail::RunEntry(
      &HoldEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_hold.connects == std::vector<int>{1, 1});
  CHECK(g_hold.destroyed == std::vector<int>{0, 0});
}

namespace {

struct StopRuns {
  int runs = 0;
  bool reload_first = false;
  bool reload_in_stop = false;
  bool restart_in_shutdown = false;
  bool reload_in_shutdown = false;
  bool reload_in_release = false;
  bool fail_in_stop = false;
  rex::i32 code_in_shutdown = 0;
  int relaunches = 0;
  std::vector<bool> unloaded_at_stop;
};

StopRuns g_stop;

/** Records whether the run unloads to core when OnShutdownBegin runs. */
class StopApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  StopApp() : ObjectApp("stop_reload") {}

 protected:
  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    return root.SetText(rex::SettingLayer::kTitle, folder_.path.string());
  }

  void OnShutdownBegin() override {
    g_stop.unloaded_at_stop.push_back(rex::app::detail::IsUnloaded());
    if (g_stop.reload_in_stop) {
      rex::app::RequestReload();
    }
    if (g_stop.fail_in_stop) {
      CHECK_FALSE(
          ReportStepFailure("stop", rex::Error(rex::ErrorCategory::kRuntime, "stop failed")));
    }
  }

  void OnShutdown() override {
    if (g_stop.restart_in_shutdown && g_stop.runs == 1) {
      rex::app::RequestRestart();
    }
    if (g_stop.reload_in_shutdown) {
      rex::app::RequestReload();
    }
    if (g_stop.code_in_shutdown != 0) {
      rex::app::RequestShutdown(g_stop.code_in_shutdown);
    }
  }

  void OnShutdownEnd() override {
    if (g_stop.reload_in_release) {
      rex::app::RequestReload();
    }
  }

 private:
  rex::test::TempFolder folder_{"rex_stop_reload_"};
};

int StopEntry(const rex::CLIArgList&) {
  StopApp app;
  const int run = ++g_stop.runs;
  const bool started = app.Init(rex::CLIArgList::Parse(std::span<const std::string>{})).has_value();
  CHECK(started);
  if (started) {
    if (run == 1 && g_stop.reload_first) {
      rex::app::RequestReload();
    } else {
      rex::app::RequestShutdown(0);
    }
  }
  return app.Shutdown();
}

struct StopFixture {
  StopFixture() {
    g_stop = {};
    rex::app::detail::SetRelaunchForTest(
        [](std::span<const std::string>) -> rex::Result<void> {
          ++g_stop.relaunches;
          return rex::Ok();
        },
        true);
  }
  ~StopFixture() { rex::app::detail::SetRelaunchForTest(nullptr, true); }
};

}  // namespace

REX_TEST_CASE_METHOD(StopFixture, "a reload is decided before OnShutdownBegin runs",
                     "[app][reload]") {
  g_stop.reload_first = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_stop.runs == 2);
  CHECK(g_stop.unloaded_at_stop == std::vector<bool>{true, false});
}

REX_TEST_CASE_METHOD(StopFixture, "a reload requested from OnShutdownBegin starts no second run",
                     "[app][reload]") {
  g_stop.reload_in_stop = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_stop.runs == 1);
  CHECK(g_stop.unloaded_at_stop == std::vector<bool>{false});
}

REX_TEST_CASE_METHOD(StopFixture,
                     "a restart requested from OnShutdown after a reload was decided is discarded",
                     "[app][reload]") {
  g_stop.reload_first = true;
  g_stop.restart_in_shutdown = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_stop.runs == 2);
  CHECK(g_stop.relaunches == 0);
}

REX_TEST_CASE_METHOD(
    StopFixture, "a failure code requested from OnShutdown after a reload was decided ends the run",
    "[app][reload]") {
  g_stop.reload_first = true;
  g_stop.code_in_shutdown = 1;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 1);
  CHECK(g_stop.runs == 1);
  CHECK(g_stop.relaunches == 0);
}

REX_TEST_CASE_METHOD(StopFixture,
                     "a step failed in OnShutdownBegin after a reload was decided ends the run",
                     "[app][reload]") {
  g_stop.reload_first = true;
  g_stop.fail_in_stop = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == static_cast<int>(rex::ExitCode::kFailure));
  CHECK(g_stop.runs == 1);
}

REX_TEST_CASE_METHOD(StopFixture, "a reload requested from OnShutdown starts no second run",
                     "[app][reload]") {
  g_stop.reload_in_shutdown = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_stop.runs == 1);
}

REX_TEST_CASE_METHOD(StopFixture, "a reload requested from OnShutdownEnd starts no second run",
                     "[app][reload]") {
  g_stop.reload_in_release = true;
  const int code = rex::app::detail::RunEntry(
      &StopEntry, rex::CLIArgList::Parse(std::span<const std::string>{}), {});
  CHECK(code == 0);
  CHECK(g_stop.runs == 1);
}
