/**
 * @file        tests/unit/gpu/graphics_system_test.cpp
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
#include <cstdint>
#include <format>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <imgui.h>

#include <rex/cli.h>
#include <rex/exit_code.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system_impl.h>
#include <rex/gpu/xenos_graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/kernel/xd3d.h>
#include <rex/logging/logger.h>
#include <rex/ppc/context.h>
#include <rex/ppc/mmio.h>
#include <rex/xenos/register.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/heap.h>
#include <rex/app_info.h>
#include <rex/kernel/title_runtime.h>
#include <rex/setting.h>
#include <rex/title.h>

#include "codegen/tool_runtime.h"
#include "fake_title_context.h"
#include "gpu/graphics_system.h"
#include "kernel/kernel_fixture.h"
#include "kernel/title_context.h"
#include "kernel/title_state.h"
#include "kernel/title_fixture.h"
#include "temp_folder.h"
#include "test_memory.h"
#include "ui/ui_harness.h"
#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/hid/input_system.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

namespace {

using namespace std::chrono_literals;

struct FakeData {
  std::atomic<bool> every_wait_is_new_frame{true};
  std::atomic<bool> frame_limit_applied{false};
  std::atomic<rex::u32> new_frames{0};
  std::atomic<rex::u32> presents{0};
  std::atomic<rex::u32> plain_presents{0};
  std::atomic<rex::u32> ring_calls{0};
  std::atomic<rex::u32> write_back_calls{0};
  std::atomic<rex::u32> last_write_index{0};
  std::atomic<rex::u32> last_write_value{0};
  std::atomic<bool> device_lost{false};
  std::mutex mutex;
  std::vector<std::string> events;

  void Log(std::string event) {
    std::lock_guard lock(mutex);
    events.push_back(std::move(event));
  }

  std::vector<std::string> Events() {
    std::lock_guard lock(mutex);
    return events;
  }

  void Reset() {
    {
      std::lock_guard lock(mutex);
      events.clear();
    }
    every_wait_is_new_frame = true;
    frame_limit_applied = false;
    new_frames = 0;
    presents = 0;
    plain_presents = 0;
    ring_calls = 0;
    write_back_calls = 0;
    last_write_index = 0;
    last_write_value = 0;
    device_lost = false;
  }
};

FakeData g_fake;

class PlainDriver final : public rex::Module, public rex::gpu::IGraphicsDriver {
 public:
  explicit PlainDriver(rex::ModuleName name = rex::ModuleName("rexgpu-plain"),
                       bool fail_init = false)
      : name_(name), fail_init_(fail_init) {}

  const rex::ModuleName& GetName() const override { return name_; }
  REX_SERVES(rex::gpu::IGraphicsDriver)

  rex::Result<void> Init() override {
    if (fail_init_) {
      return rex::Err(rex::ErrorCategory::kRuntime, "the fake device does not open");
    }
    return {};
  }
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return true; }
  void EndPresent() override { ++g_fake.plain_presents; }
  void RenderOverlays(ImDrawData&) override {}

 private:
  rex::ModuleName name_;
  bool fail_init_;
};

class FakeDriver final : public rex::Module, public rex::gpu::IXenosGraphicsDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName("rexgpu-fake"))
  REX_SERVES(rex::gpu::IGraphicsDriver)

  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    g_fake.Log("wait");
    const bool fresh = g_fake.every_wait_is_new_frame.load();
    if (fresh) {
      ++g_fake.new_frames;
    }
    return {.new_frame = fresh, .frame_limit_applied = g_fake.frame_limit_applied.load()};
  }
  void ResizeSurface(rex::u32 width, rex::u32 height) override {
    g_fake.Log("resize " + std::to_string(width) + " " + std::to_string(height));
  }
  rex::Result<void> SetSurface(const rex::NativeWindow& window) override {
    g_fake.Log(std::format("surface {:x}", reinterpret_cast<std::uintptr_t>(window.window)));
    return {};
  }
  bool BeginPresent() override {
    g_fake.Log("begin");
    return true;
  }
  void RenderOverlays(ImDrawData&) override { g_fake.Log("overlays"); }
  bool IsDeviceLost() const override { return g_fake.device_lost.load(); }
  void EndPresent() override {
    g_fake.Log("end");
    ++g_fake.presents;
  }

  void InitializeRingBuffer(rex::u32, rex::u32) override { ++g_fake.ring_calls; }
  void EnableReadPointerWriteBack(rex::u32, rex::u32) override { ++g_fake.write_back_calls; }
  rex::u32 ReadRegister(rex::u32) override { return 7; }
  void WriteRegister(rex::u32 index, rex::u32 value) override {
    g_fake.last_write_index = index;
    g_fake.last_write_value = value;
  }
};

/** Registers the fake drivers, and fakes under the names of the Xenos modules. */
class FakeGraphicsProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("fake_graphics"))

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    auto* modules = factory.Get<rex::IModuleManager>();
    for (rex::IModule* driver : std::initializer_list<rex::IModule*>{&fake_, &plain_, &broken_,
                                                                     &d3d12_, &vulkan_, &null_}) {
      REX_TRY_VOID(modules->Register(*driver));
    }
    return {};
  }

 private:
  FakeDriver fake_;
  PlainDriver plain_;
  PlainDriver broken_{rex::ModuleName("rexgpu-broken"), true};
  PlainDriver d3d12_{rex::modules::kGraphicsXenosD3D12};
  PlainDriver vulkan_{rex::modules::kGraphicsXenosVulkan};
  PlainDriver null_{rex::modules::kGraphicsXenosNull};
};

class GraphicsApp final : public rex::test::ObjectApp<rex::codegen::ToolApp> {
 public:
  explicit GraphicsApp(std::string driver, bool with_ui = false, std::string frame_limit = {})
      : ObjectApp("graphics_test"),
        driver_(std::move(driver)),
        with_ui_(with_ui),
        frame_limit_(std::move(frame_limit)) {
    // The window opens through the fake UI, whose state another test may have left behind.
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    g_fake.Reset();
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitlePaths();
  }

  rex::Result<void> StartApp() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  bool Pump() { return RunFrame(); }

  int device_losses = 0;

  rex::Result<rex::codegen::ToolRuntime> OpenTitle() { return Open(folder_.path); }

  rex::gpu::IGraphicsSystemImpl* GetGraphicsControl() {
    return GetPrivateInterfaceFactory().Get<rex::gpu::IGraphicsSystemImpl>();
  }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    for (rex::IModule* module : {static_cast<rex::IModule*>(&graphics_provider_),
                                 static_cast<rex::IModule*>(&ui_provider_)}) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    for (const rex::ModuleName& name :
         {rex::ModuleName("rexgpu-broken"), rex::ModuleName("rexgpu-plain"),
          rex::ModuleName("rexgpu-fake"), rex::modules::kGraphicsXenosD3D12,
          rex::modules::kGraphicsXenosVulkan, rex::modules::kGraphicsXenosNull}) {
      list.push_back({.name = name});
    }
    if (with_ui_) {
      list.push_back({.name = rex::ModuleName("rexui-fake")});
    }
    return list;
  }

  void OnGraphicsDeviceLost() override {
    ++device_losses;
    ToolApp::OnGraphicsDeviceLost();
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(ToolApp::OnConfigure(settings));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, driver_));
    if (with_ui_) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-fake"));
    }
    if (!frame_limit_.empty()) {
      REX_TRY_VOID(
          GetGraphics().GetSettings().frame_limit.SetText(rex::SettingLayer::kTitle, frame_limit_));
    }
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_graphics_"};
  FakeGraphicsProvider graphics_provider_;
  rex::test_ui::FakeUIProvider ui_provider_;
  std::string driver_;
  bool with_ui_;
  std::string frame_limit_;
};

struct WarningSink final : rex::log::ILogSink {
  void Write(const rex::log::Message& message) override {
    if (message.text.find("has no Xenos graphics driver") != std::string_view::npos) {
      ++count;
    }
  }
  void Flush() override {}
  std::atomic<int> count{0};
};

bool WaitFor(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!done() && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  return done();
}

constexpr rex::u32 kRegisterBase = rex::ppc::MMIOBlockBase(rex::ppc::MMIOBlock::kGPU);

}  // namespace

REX_TEST_CASE("present thread order", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 3; }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  const std::vector<std::string> pattern = {"wait", "begin", "end"};
  REQUIRE(events.size() >= 9);
  for (size_t i = 0; i < events.size(); ++i) {
    CAPTURE(i);
    CHECK(events[i] == pattern[i % pattern.size()]);
  }
}

REX_TEST_CASE("resize before begin", "[gpu]") {
  GraphicsApp app("rexgpu-fake", true);
  REQUIRE(app.StartApp());
  const std::string resize = "resize " + std::to_string(rex::test_ui::g_ui.width) + " " +
                             std::to_string(rex::test_ui::g_ui.height);
  REQUIRE(WaitFor([&] {
    for (const std::string& event : g_fake.Events()) {
      if (event == resize) {
        return true;
      }
    }
    return false;
  }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  bool seen = false;
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i] == resize) {
      seen = true;
      REQUIRE(i + 1 < events.size());
      CHECK(events[i + 1] == "begin");
    }
  }
  CHECK(seen);
}

REX_TEST_CASE("a new native window reaches the driver before the next begin", "[gpu]") {
  GraphicsApp app("rexgpu-fake", true);
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 1; }));
  const auto has_event = [](std::string_view wanted) {
    for (const std::string& event : g_fake.Events()) {
      if (event == wanted) {
        return true;
      }
    }
    return false;
  };
  const auto deliver = [](rex::ui::UIEvent::Type type, std::uintptr_t native_window) {
    rex::test_ui::Deliver([type, native_window](rex::ui::IUIEventListener& listener) {
      rex::test_ui::g_ui.native_window = native_window;
      listener.OnUIEvent(rex::ui::UIEvent(type));
    });
  };
  deliver(rex::ui::UIEvent::Type::kMinimized, 0);
  app.Pump();
  REQUIRE(WaitFor([&] { return has_event("surface 0"); }));
  deliver(rex::ui::UIEvent::Type::kRestored, 0x5678);
  app.Pump();
  REQUIRE(WaitFor([&] { return has_event("surface 5678"); }));
  app.Shutdown();

  const std::vector<std::string> events = g_fake.Events();
  std::vector<std::string> surfaces;
  for (size_t i = 0; i < events.size(); ++i) {
    if (events[i].starts_with("surface")) {
      surfaces.push_back(events[i]);
      if (events[i] != "surface 1234" && i + 1 < events.size()) {
        CHECK((events[i + 1] == "begin" || events[i + 1].starts_with("resize")));
      }
    }
  }
  CHECK(surfaces ==
        std::vector<std::string>{"surface 1234", "surface 0", "surface 5678", "surface 0"});
  CHECK(events.back() == "surface 0");
}

REX_TEST_CASE("the driver gets no window area while the window is minimized", "[gpu]") {
  GraphicsApp app("rexgpu-fake", true);
  REQUIRE(app.StartApp());
  const auto has_event = [](std::string_view wanted) {
    const std::vector<std::string> events = g_fake.Events();
    return std::ranges::find(events, wanted) != events.end();
  };
  const auto deliver = [&app](rex::ui::UIEvent::Type type) {
    rex::test_ui::Deliver([type](rex::ui::IUIEventListener& listener) {
      listener.OnUIEvent(rex::ui::UIEvent(type));
    });
    app.Pump();
  };
  deliver(rex::ui::UIEvent::Type::kMinimized);
  REQUIRE(WaitFor([&] { return has_event("resize 0 0"); }));

  rex::test_ui::DeliverResize(800, 600);
  app.Pump();
  const rex::u32 presents = g_fake.presents.load();
  REQUIRE(WaitFor([presents] { return g_fake.presents.load() >= presents + 2; }));
  CHECK_FALSE(has_event("resize 800 600"));

  deliver(rex::ui::UIEvent::Type::kRestored);
  CHECK(WaitFor([&] { return has_event("resize 800 600"); }));
  app.Shutdown();
}

REX_TEST_CASE("frame limit paces presents", "[gpu]") {
  GraphicsApp app("rexgpu-fake", false, "50");
  REQUIRE(app.StartApp());
  REQUIRE(WaitFor([] { return g_fake.presents.load() >= 1; }));
  const rex::u32 first = g_fake.presents.load();
  const auto start = std::chrono::steady_clock::now();
  std::this_thread::sleep_for(2s);
  const rex::u32 presented = g_fake.presents.load() - first;
  const double seconds =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  app.Shutdown();
  CHECK(presented >= 50);
  CHECK(presented <= seconds * 50.0 + 2.0);
}

REX_TEST_CASE("the frame limit does not delay the presents after the driver applies it", "[gpu]") {
  GraphicsApp app("rexgpu-fake", false, "1");
  g_fake.frame_limit_applied = true;
  REQUIRE(app.StartApp());
  CHECK(WaitFor([] { return g_fake.presents.load() >= 20; }));
  app.Shutdown();
}

REX_TEST_CASE("API serves the graphics system only while the app runs", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
  REQUIRE(app.StartApp());
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == &app.GetGraphics());
  app.Shutdown();
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
}

REX_TEST_CASE("a lost graphics device ends the program with a failure", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  REQUIRE(app.StartApp());
  CHECK(app.Pump());
  CHECK(app.device_losses == 0);
  g_fake.device_lost = true;
  CHECK_FALSE(app.Pump());
  CHECK_FALSE(app.Pump());
  CHECK(app.device_losses == 1);
  CHECK(app.Shutdown() == static_cast<int>(rex::ExitCode::kFailure));
}

REX_TEST_CASE("frame stats count new frames", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  REQUIRE(app.StartApp());
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  g_fake.every_wait_is_new_frame = false;
  const rex::u32 first = g_fake.presents.load();
  REQUIRE(WaitFor([&] { return g_fake.presents.load() >= first + 5; }));
  const rex::u32 started_with = g_fake.new_frames.load();
  const rex::u64 counted = graphics.GetFrameStats().frame_count;
  CHECK(counted <= started_with);
  g_fake.every_wait_is_new_frame = true;
  const rex::u32 before = g_fake.new_frames.load();
  REQUIRE(WaitFor([&] { return g_fake.new_frames.load() >= before + 10; }));
  g_fake.every_wait_is_new_frame = false;
  const rex::u32 settled = g_fake.presents.load();
  REQUIRE(WaitFor([&] { return g_fake.presents.load() >= settled + 3; }));

  const rex::gpu::FrameStats stats = graphics.GetFrameStats();
  CHECK(stats.frame_count == g_fake.new_frames.load());
  CHECK(stats.fps >= 0.0);

  graphics.CountTitleFrame();
  CHECK(graphics.GetFrameStats().frame_count == stats.frame_count + 1);
  app.Shutdown();
}

REX_TEST_CASE("vd calls with no driver at all do not warn", "[gpu]") {
  GraphicsApp app("none");
  WarningSink sink;
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  auto sink_guard = REX_LOGGER().AddSink(sink);
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  CHECK_FALSE(graphics.HasDriver());
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  state.InitializeGPURingBuffer(0x1000, 9);
  state.EnableGPUReadPointerWriteBack(0x2000, 6);
  CHECK(sink.count.load() == 0);
  sink_guard.Reset();
}

REX_TEST_CASE("vd calls and registers reach a xenos driver", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  rex::gpu::IGraphicsSystem& graphics = app.GetGraphics();
  CHECK(graphics.HasDriver());
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  state.InitializeGPURingBuffer(0x1000, 9);
  state.EnableGPUReadPointerWriteBack(0x2000, 6);
  rex::ppc::MMIOStore32(kRegisterBase + 0x20 * 4, 0x55);
  CHECK(rex::ppc::MMIOLoad32(kRegisterBase + 0x20 * 4) == 7);
  CHECK(g_fake.ring_calls.load() == 1);
  CHECK(g_fake.write_back_calls.load() == 1);
  CHECK(g_fake.last_write_index.load() == 0x20);
  CHECK(g_fake.last_write_value.load() == 0x55);
}

REX_TEST_CASE("an app presents with a driver that is not Xenos", "[gpu]") {
  GraphicsApp app("rexgpu-plain");
  REQUIRE(app.StartApp());
  CHECK(app.GetGraphics().HasDriver());
  REQUIRE(WaitFor([] { return g_fake.plain_presents.load() >= 1; }));
  app.Shutdown();
}

REX_TEST_CASE("registers and the write back work with a driver that is not Xenos", "[gpu]") {
  GraphicsApp app("rexgpu-plain");
  auto tool = app.OpenTitle();
  REQUIRE(tool);
  auto& state = StateOf(tool->GetRuntime());
  REQUIRE(state.AttachSystems(app.GetGraphicsControl(), nullptr, nullptr, nullptr, nullptr,
                              rex::VideoMode{}));
  auto& memory = *state.GetAddressSpace();
  const rex::u32 block = memory.Alloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  const rex::u32 writeback = memory.GetPhysicalAddress(block);
  state.EnableGPUReadPointerWriteBack(writeback, 6);
  rex::ppc::MMIOStore32(kRegisterBase + 0x20 * 4, 0x55);
  CHECK(rex::ppc::MMIOLoad32(kRegisterBase + 0x20 * 4) == 0x55);
  rex::ppc::MMIOStore32(kRegisterBase + static_cast<rex::u32>(rex::xenos::Register::CP_RB_WPTR) * 4,
                        9);
  CHECK(memory.TranslatePhysical<const rex::be_u32*>(writeback)->Load(std::memory_order_acquire) ==
        9);
}

REX_TEST_CASE("gpu.driver selects between the drivers of one program", "[gpu]") {
  for (const std::string_view name : {"rexgpu-fake", "rexgpu-plain"}) {
    CAPTURE(name);
    GraphicsApp app{std::string(name)};
    REQUIRE(app.StartApp());
    CHECK(app.GetGraphics().GetDriverName() == name);
    const bool fake = name == "rexgpu-fake";
    REQUIRE(
        WaitFor([fake] { return (fake ? g_fake.presents : g_fake.plain_presents).load() >= 1; }));
    CHECK((fake ? g_fake.plain_presents : g_fake.presents).load() == 0);
    app.Shutdown();
  }
}

REX_TEST_CASE("an empty gpu.driver takes the first declared driver that starts", "[gpu]") {
  GraphicsApp app("");
  REQUIRE(app.StartApp());
  CHECK(app.GetGraphics().GetDriverName() == "rexgpu-plain");
  REQUIRE(WaitFor([] { return g_fake.plain_presents.load() >= 1; }));
  app.Shutdown();
}

REX_TEST_CASE("the loaded graphics driver does not unload", "[gpu]") {
  GraphicsApp app("rexgpu-fake");
  REQUIRE(app.StartApp());
  rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
  REQUIRE(modules);
  const auto refused = modules->Unload(rex::ModuleName("rexgpu-fake"));
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message.find("it is the graphics driver") != std::string::npos);
  CHECK(app.GetGraphics().GetDriverName() == "rexgpu-fake");
  app.Shutdown();
}

REX_TEST_CASE("the next name of gpu.driver runs when the device of the first fails", "[gpu]") {
  GraphicsApp app("rexgpu-broken,rexgpu-plain");
  REQUIRE(app.StartApp());
  CHECK(app.GetGraphics().GetDriverName() == "rexgpu-plain");
  REQUIRE(WaitFor([] { return g_fake.plain_presents.load() >= 1; }));
  app.Shutdown();
}

REX_TEST_CASE("a later run loads the driver its own gpu.driver names", "[gpu]") {
  for (const std::string_view name : {"rexgpu-plain", "rexgpu-fake"}) {
    CAPTURE(name);
    GraphicsApp app{std::string(name)};
    REQUIRE(app.StartApp());
    CHECK(app.GetGraphics().GetDriverName() == name);
    app.Shutdown();
  }
}

REX_TEST_CASE("GetProcessRuntime is the loaded runtime and null after Unload", "[gpu][runtime]") {
  rex::test::LoadedTitle loaded;
  CHECK(REX_RUNTIME() == &loaded.runtime);
  loaded.runtime.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  CHECK(REX_RUNTIME() == nullptr);
}

namespace settings_scope_tests {

namespace {

class GPUApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit GPUApp(std::string driver) : ObjectApp("gpu_scope_test"), driver_(std::move(driver)) {}

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = rex::modules::kGraphicsXenosNull});
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "none"));
    REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, driver_));
    return rex::Ok();
  }

 private:
  std::string driver_;
  rex::test::TempFolder folder_{"rex_gpu_scope_"};
};

bool HasScope(std::string_view scope) {
  return !REX_SETTINGS().Enumerate(scope).empty();
}

}  // namespace

REX_TEST_CASE("with no provider the GPU scopes are absent", "[gpu][settings]") {
  GPUApp app("none");
  REQUIRE(app.Start());
  CHECK_FALSE(HasScope("gpu.xenos"));
  CHECK_FALSE(HasScope("gpu.vulkan"));
  CHECK_FALSE(HasScope("gpu.d3d12"));
  app.Shutdown();
}

REX_TEST_CASE("the null Xenos provider brings the gpu.xenos scope", "[gpu][settings]") {
  GPUApp app("rexgpu-xenos-null");
  REQUIRE(app.Start());
  CHECK(HasScope("gpu.xenos"));
  CHECK_FALSE(HasScope("gpu.vulkan"));
  CHECK_FALSE(HasScope("gpu.d3d12"));
  app.Shutdown();
}

REX_TEST_CASE("two runs in one process start the null driver", "[gpu][settings]") {
  for (int run = 0; run < 2; ++run) {
    CAPTURE(run);
    GPUApp app("rexgpu-xenos-null");
    REQUIRE(app.Start());
    CHECK(app.GetGraphics().HasDriver());
    CHECK(app.GetGraphics().GetDriverName() == "rexgpu-xenos-null");
    CHECK(HasScope("gpu.xenos"));
    app.Shutdown();
    CHECK_FALSE(HasScope("gpu.xenos"));
  }
}

REX_TEST_CASE("loading a provider adds its scope and unloading removes it", "[gpu][settings]") {
  GPUApp app("rexgpu-xenos-null");
  CHECK_FALSE(HasScope("gpu.xenos"));
  REQUIRE(app.Start());
  CHECK(HasScope("gpu.xenos"));
  app.Shutdown();
  CHECK_FALSE(HasScope("gpu.xenos"));
}

}  // namespace settings_scope_tests

namespace driver_exchange_tests {

namespace {

struct Journal {
  void Add(std::string entry) {
    std::lock_guard lock(mutex);
    entries.push_back(std::move(entry));
  }

  std::vector<std::string> Take() {
    std::lock_guard lock(mutex);
    return std::exchange(entries, {});
  }

  std::mutex mutex;
  std::vector<std::string> entries;
};

class RecordingDriver final : public rex::gpu::IXenosGraphicsDriver {
 public:
  RecordingDriver(Journal& journal, std::string tag) : journal_(journal), tag_(std::move(tag)) {}

  rex::Result<void> SetSurface(const rex::NativeWindow& window) override {
    Record(window.type == rex::NativeWindow::Type::kNone ? "release" : "surface");
    return {};
  }
  rex::Result<void> AttachTitle(const rex::TitleInfo&, rex::IPhysicalMemory&,
                                rex::IPhysicalWriteWatch&, rex::IGuestInterrupts&) override {
    Record("attach");
    if (fail_attach) {
      return rex::Err(rex::ErrorCategory::kRuntime, "no device");
    }
    return {};
  }
  void DetachTitle() override { Record("detach"); }
  void OnVBlank(rex::IGuestInterrupts&) override { ++calls; }
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    ++calls;
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override { ++calls; }
  bool BeginPresent() override {
    ++calls;
    return true;
  }
  void EndPresent() override {
    ++calls;
    ++presents;
  }
  void RenderOverlays(ImDrawData&) override { ++calls; }
  void InitializeRingBuffer(rex::u32 address, rex::u32 size_log2) override {
    Record(std::format("ring {:x} {}", address, size_log2));
  }
  void EnableReadPointerWriteBack(rex::u32 address, rex::u32 block_size_log2) override {
    Record(std::format("writeback {:x} {}", address, block_size_log2));
  }
  rex::u32 ReadRegister(rex::u32) override {
    ++calls;
    return 7;
  }
  void WriteRegister(rex::u32, rex::u32) override { ++calls; }

  std::atomic<rex::u32> calls{0};
  std::atomic<rex::u32> presents{0};
  bool fail_attach = false;

 private:
  void Record(std::string_view what) {
    ++calls;
    journal_.Add(std::format("{} {}", tag_, what));
  }

  Journal& journal_;
  std::string tag_;
};

std::vector<std::string> AttachOf(std::string_view tag) {
  return {std::format("{} surface", tag), std::format("{} attach", tag),
          std::format("{} ring 1000 9", tag), std::format("{} writeback 2000 6", tag)};
}

rex::NativeWindow FakeWindow() {
  static int handle = 0;
  rex::NativeWindow window;
  window.type = rex::NativeWindow::Type::kWin32;
  window.window = &handle;
  return window;
}

std::atomic<rex::u64> g_routine_first{0};
std::atomic<rex::u64> g_routine_second{0};
std::atomic<rex::u32> g_routine_runs{0};

void InterruptRoutine(PPCContext& ctx, rex::u8*) {
  g_routine_first = ctx.r3.u64;
  g_routine_second = ctx.r4.u64;
  ++g_routine_runs;
  ctx.r3.u64 = 0;
}

class VblankDriver final : public rex::gpu::IGraphicsDriver {
 public:
  explicit VblankDriver(rex::u32 routine) : routine_(routine) {}

  void OnVBlank(rex::IGuestInterrupts& interrupts) override {
    if (std::this_thread::get_id() == creator_) {
      ++wrong_thread;
    }
    const std::array<rex::u64, 2> arguments = {11, 22};
    const std::array<rex::u64, 6> too_many{};
    if (!interrupts.RunInterruptRoutine(routine_, arguments, 2)) {
      ++failed;
    }
    if (interrupts.RunInterruptRoutine(0, arguments, 2) ||
        interrupts.RunInterruptRoutine(routine_, too_many, 2) ||
        interrupts.RunInterruptRoutine(routine_, arguments, 6) ||
        interrupts.RunInterruptRoutine(4, arguments, 2)) {
      ++accepted;
    }
    ++vblanks;
  }
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return false; }
  void EndPresent() override {}
  void RenderOverlays(ImDrawData&) override {}

  std::atomic<rex::u32> vblanks{0};
  std::atomic<rex::u32> wrong_thread{0};
  std::atomic<rex::u32> failed{0};
  std::atomic<rex::u32> accepted{0};

 private:
  rex::u32 routine_;
  std::thread::id creator_ = std::this_thread::get_id();
};

class DetachOrderDriver final : public rex::gpu::IGraphicsDriver {
 public:
  rex::Result<void> AttachTitle(const rex::TitleInfo&, rex::IPhysicalMemory&,
                                rex::IPhysicalWriteWatch&, rex::IGuestInterrupts&) override {
    detaching_ = false;
    return {};
  }
  void DetachTitle() override {
    detaching_ = true;
    std::this_thread::sleep_for(20ms);
  }
  void OnVBlank(rex::IGuestInterrupts&) override {
    if (detaching_) {
      ++late;
    } else {
      ++vblanks;
    }
  }
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return false; }
  void EndPresent() override {}
  void RenderOverlays(ImDrawData&) override {}

  std::atomic<rex::u32> vblanks{0};
  std::atomic<rex::u32> late{0};

 private:
  std::atomic<bool> detaching_{false};
};

class XD3DDriver final : public rex::gpu::IGraphicsDriver {
 public:
  rex::kernel::xd3d::DeviceBase* GetXD3DDevice() override { return &device; }
  rex::gpu::FrameStatus WaitForFrame(rex::u32) override {
    std::this_thread::sleep_for(1ms);
    return {};
  }
  void ResizeSurface(rex::u32, rex::u32) override {}
  bool BeginPresent() override { return false; }
  void EndPresent() override {}
  void RenderOverlays(ImDrawData&) override {}

  rex::kernel::xd3d::DeviceBase device;
};

}  // namespace

REX_TEST_CASE("a graphics driver is exchanged under a loaded title", "[gpu]") {
  rex::test::ReleaseTestMemory();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  Journal journal;
  RecordingDriver first(journal, "a");
  RecordingDriver second(journal, "b");
  rex::gpu::GraphicsSystem graphics;
  graphics.OnNativeWindowChanged(FakeWindow());
  REQUIRE(graphics.AttachDriver(first));
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, title, title, title));
  graphics.InitializeRingBuffer(0x1000, 9);
  graphics.EnableReadPointerWriteBack(0x2000, 6);
  REQUIRE(WaitFor([&] { return first.presents.load() >= 1; }));
  CHECK(journal.Take() == AttachOf("a"));

  graphics.DetachDriver();
  CHECK(journal.Take() == std::vector<std::string>{"a detach", "a release"});
  CHECK_FALSE(graphics.HasDriver());
  const rex::u32 calls = first.calls.load();
  graphics.WriteRegister(0x20, 0x55);
  CHECK(graphics.ReadRegister(0x20) == 0x55);

  REQUIRE(graphics.AttachDriver(second));
  REQUIRE(WaitFor([&] { return second.presents.load() >= 1; }));
  CHECK(journal.Take() == AttachOf("b"));
  CHECK(first.calls.load() == calls);

  REQUIRE(graphics.AttachDriver(first));
  CHECK(journal.Take() == std::vector<std::string>{"b detach", "b release", "a surface", "a attach",
                                                   "a ring 1000 9", "a writeback 2000 6"});

  second.fail_attach = true;
  CHECK_FALSE(graphics.AttachDriver(second));
  CHECK(journal.Take() == std::vector<std::string>{"a detach", "a release", "b surface", "b attach",
                                                   "b detach", "b release"});
  CHECK_FALSE(graphics.HasDriver());
  const rex::u32 after_failure = second.calls.load();

  const rex::u32 presented = first.presents.load();
  REQUIRE(graphics.AttachDriver(first));
  REQUIRE(WaitFor([&] { return first.presents.load() > presented; }));
  CHECK(journal.Take() == AttachOf("a"));
  CHECK(second.calls.load() == after_failure);
  graphics.DetachTitle();
  graphics.DetachDriver();
}

REX_TEST_CASE("no vblank reaches a driver once its title detach began", "[gpu]") {
  rex::test::ReleaseTestMemory();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  DetachOrderDriver driver;
  rex::gpu::GraphicsSystem graphics;
  REQUIRE(graphics.GetSettings().vblank_rate.Set(1000.0));
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, title, title, title));
  REQUIRE(graphics.AttachDriver(driver));
  REQUIRE(WaitFor([&] { return driver.vblanks.load() >= 2; }));
  graphics.DetachDriver();
  CHECK(driver.late.load() == 0);

  REQUIRE(graphics.AttachDriver(driver));
  const rex::u32 vblanks = driver.vblanks.load();
  REQUIRE(WaitFor([&] { return driver.vblanks.load() >= vblanks + 2; }));
  graphics.DetachTitle();
  CHECK(driver.late.load() == 0);
  graphics.DetachDriver();
}

REX_TEST_CASE("a title does not read the registers of the one before it", "[gpu]") {
  rex::test::ReleaseTestMemory();
  rex::test::FakeTitleContext first(rex::test::GetTestMemory());
  rex::test::FakeTitleContext second(rex::test::GetTestMemory());
  rex::gpu::GraphicsSystem graphics;
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, first, first, first));
  graphics.WriteRegister(0x20, 0x55);
  CHECK(graphics.ReadRegister(0x20) == 0x55);
  graphics.DetachTitle();

  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, second, second, second));
  CHECK(graphics.ReadRegister(0x20) == 0);
  graphics.DetachTitle();
}

REX_TEST_CASE("the vblank thread runs a guest function until the driver detaches", "[gpu]") {
  g_routine_runs = 0;
  rex::test::KernelFixture fixture;
  rex::kernel::TitleRuntime& runtime = fixture.GetRuntime();
  const rex::u32 routine =
      StateOf(runtime).GetFunctionDispatcher()->AllocateThunk(&InterruptRoutine, 0);
  REQUIRE(routine != 0);
  rex::kernel::TitleContext context(runtime);
  VblankDriver driver(routine);
  rex::gpu::GraphicsSystem graphics;
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, context, context, context));
  REQUIRE(graphics.AttachDriver(driver));
  REQUIRE(WaitFor([&] { return driver.vblanks.load() >= 2; }));
  graphics.DetachDriver();

  const rex::u32 vblanks = driver.vblanks.load();
  std::this_thread::sleep_for(100ms);
  CHECK(driver.vblanks.load() == vblanks);
  CHECK(g_routine_runs.load() == vblanks);
  CHECK(g_routine_first.load() == 11);
  CHECK(g_routine_second.load() == 22);
  CHECK(driver.wrong_thread.load() == 0);
  CHECK(driver.failed.load() == 0);
  CHECK(driver.accepted.load() == 0);
  graphics.DetachTitle();
}

REX_TEST_CASE("the guest vblank rate follows the title and gpu.vblank_rate, not gpu.vsync",
              "[gpu]") {
  rex::test::ReleaseTestMemory();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  DetachOrderDriver driver;
  rex::gpu::GraphicsSystem graphics;
  REQUIRE(graphics.GetSettings().vsync.Set(false));
  const rex::TitleInfo one_hertz{.video_mode = {.refresh_rate = 1.0f}};
  REQUIRE(graphics.AttachDriver(driver));

  REQUIRE(graphics.AttachTitle(one_hertz, title, title, title));
  std::this_thread::sleep_for(300ms);
  CHECK(driver.vblanks.load() == 0);
  graphics.SetRefreshRate(1000);
  REQUIRE(WaitFor([&] { return driver.vblanks.load() >= 20; }));
  graphics.DetachTitle();

  REQUIRE(graphics.AttachTitle(one_hertz, title, title, title));
  const rex::u32 before = driver.vblanks.load();
  std::this_thread::sleep_for(300ms);
  CHECK(driver.vblanks.load() == before);
  graphics.SetRefreshRate(1);
  REQUIRE(graphics.GetSettings().vblank_rate.Set(1000.0));
  REQUIRE(WaitFor([&] { return driver.vblanks.load() >= before + 20; }));
  graphics.DetachTitle();
  graphics.DetachDriver();
}

REX_TEST_CASE("a driver with an XD3D device cannot be replaced while a title is loaded", "[gpu]") {
  rex::test::ReleaseTestMemory();
  rex::test::FakeTitleContext title(rex::test::GetTestMemory());
  DetachOrderDriver plain;
  XD3DDriver drawing;
  rex::gpu::GraphicsSystem graphics;
  CHECK(graphics.GetXD3DDevice() == nullptr);

  REQUIRE(graphics.AttachDriver(plain));
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, title, title, title));
  const auto to_device = graphics.AttachDriver(drawing);
  REQUIRE_FALSE(to_device);
  CHECK(to_device.error().message.find("cannot be added or replaced while a title is loaded") !=
        std::string::npos);
  CHECK(graphics.HasDriver());
  CHECK(graphics.GetXD3DDevice() == nullptr);
  graphics.DetachTitle();

  REQUIRE(graphics.AttachDriver(drawing));
  CHECK(graphics.GetXD3DDevice() == &drawing.device);
  REQUIRE(graphics.AttachTitle(rex::TitleInfo{}, title, title, title));
  CHECK_FALSE(graphics.AttachDriver(plain));
  CHECK(graphics.GetXD3DDevice() == &drawing.device);
  graphics.DetachDriver();
  CHECK_FALSE(graphics.AttachDriver(plain));
  graphics.DetachTitle();
  REQUIRE(graphics.AttachDriver(plain));
  graphics.DetachDriver();
}

REX_TEST_CASE("the device of the graphics driver is selected before the device of a module",
              "[gpu]") {
  XD3DDriver drawing;
  rex::kernel::xd3d::DeviceBase module_device;
  rex::gpu::GraphicsSystem graphics;
  REQUIRE(graphics.AttachDriver(drawing));
  rex::test::LoadedTitle loaded;
  const std::array<rex::kernel::xd3d::DeviceBase*, 1> devices{&module_device};
  REQUIRE(
      StateOf(loaded.runtime)
          .AttachSystems(&graphics, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}, devices));
  CHECK(rex::kernel::xd3d::GetTitleDevice() == &drawing.device);
}

}  // namespace driver_exchange_tests
