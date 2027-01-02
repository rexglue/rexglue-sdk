#include "kernel_fixture.h"
#include "object_app.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <thread>

#include <rex/platform/thread.h>
#include <rex/apu/audio_system.h>
#include <rex/ui/ui_system.h>
#include <rex/platform/timer.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/heap.h>
#include <rex/ui/ui_system_impl.h>

#include "../benchmark_pool.h"
#include "../test_memory.h"
#include "body_failure.h"
#include "temp_folder.h"
#include "codegen/tool_runtime.h"
#include "kernel/title_fixture.h"
#include "kernel/test_access.h"

namespace rex::test {

namespace {

constexpr u32 kCodeBase = 0x8F000000;
constexpr u32 kCodeSize = 0x10000;
constexpr u32 kImageSize = 0x100000;

std::mutex g_bodies_mutex;
std::unordered_map<u32, std::function<void(Caller&)>>& Bodies() {
  static std::unordered_map<u32, std::function<void(Caller&)>> bodies;
  return bodies;
}
u32 g_next_body = 1;

u32 PutBody(std::function<void(Caller&)> body) {
  std::lock_guard lock(g_bodies_mutex);
  const u32 id = g_next_body++;
  Bodies().emplace(id, std::move(body));
  return id;
}

void TestStart(PPCContext& ctx, u8* base) {
  std::function<void(Caller&)> body;
  {
    std::lock_guard lock(g_bodies_mutex);
    auto it = Bodies().find(ctx.r3.u32);
    body = std::move(it->second);
    Bodies().erase(it);
  }
  Caller caller(ctx, base, kernel::GetCurrentRuntime());
  body(caller);
  ctx.r3.u64 = 0;
}

codegen::ToolRuntime BuildTool(codegen::ToolApp& app, const std::filesystem::path& root,
                               const std::function<void(const std::filesystem::path&)>& populate) {
  if (populate) {
    populate(root);
  }
  ResetTitlePaths();
  auto tool = app.Open(root);
  INFO((tool ? std::string() : tool.error().message));
  REQUIRE(tool.has_value());
  return std::move(*tool);
}

const kernel::ExportEntry* FindExport(kernel::ExportModule module, std::string_view name) {
  const auto table = kernel::GetExports(module);
  const auto it = std::ranges::find(table, name, &kernel::ExportEntry::name);
  return it == table.end() ? nullptr : &*it;
}

std::mutex g_failure_mutex;
std::vector<std::string> g_failures;

void AddFailure(std::string failure) {
  std::lock_guard lock(g_failure_mutex);
  g_failures.push_back(std::move(failure));
}

void CheckNoFailures() {
  std::vector<std::string> failures;
  {
    std::lock_guard lock(g_failure_mutex);
    failures.swap(g_failures);
  }
  for (const std::string& failure : failures) {
    FAIL_CHECK(failure);
  }
}

}  // namespace

/** A tool app that can host extra driver providers and pick the audio and UI drivers. */
class FixtureApp final : public rex::test::ObjectApp<codegen::ToolApp> {
 public:
  FixtureApp(std::string_view app_name, std::filesystem::path app_root,
             std::vector<IModule*> providers, std::string audio_driver, std::string ui_driver)
      : ObjectApp(app_name, std::move(app_root)),
        providers_(std::move(providers)),
        audio_driver_(std::move(audio_driver)),
        ui_driver_(std::move(ui_driver)) {}

  bool Pump() { return RunFrame(); }

  ui::IUISystemImpl* GetUIControl() {
    return GetPrivateInterfaceFactory().Get<ui::IUISystemImpl>();
  }

 protected:
  std::vector<DeclaredModule> DeclareModules() override {
    std::vector<DeclaredModule> list = ObjectApp::DeclareModules();
    for (IModule* module : providers_) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    for (const std::string* driver : {&audio_driver_, &ui_driver_}) {
      if (!driver->empty()) {
        list.push_back({.name = ModuleName(*driver)});
      }
    }
    return list;
  }

  Result<void> OnConfigure(SettingsRegistry& settings) override {
    REX_TRY_VOID(ToolApp::OnConfigure(settings));
    if (!audio_driver_.empty()) {
      REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(SettingLayer::kTitle, audio_driver_));
    }
    if (!ui_driver_.empty()) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(SettingLayer::kTitle, ui_driver_));
    }
    return Ok();
  }

 private:
  std::vector<IModule*> providers_;
  std::string audio_driver_;
  std::string ui_driver_;
};

u32 Caller::Call(kernel::ExportModule module, std::string_view name,
                 std::initializer_list<u64> args) {
  const auto* entry = FindExport(module, name);
  if (!entry || !entry->fn) {
    AddFailure("no export named " + std::string(name));
    return 0xFFFFFFFF;
  }
  return Run(entry->fn, args);
}

Caller::ResolvedExport Caller::Resolve(std::string_view name) {
  const auto* entry = FindExport(kernel::ExportModule::kXboxkrnl, name);
  if (!entry || !entry->fn) {
    AddFailure("no export named " + std::string(name));
    return ResolvedExport(nullptr);
  }
  return ResolvedExport(entry->fn);
}

Caller::ResolvedExport Caller::Resolve(::PPCFunc* fn) {
  return ResolvedExport(fn);
}

u32 Caller::Run(::PPCFunc* fn, std::initializer_list<u64> args) {
  if (!fn) {
    return 0xFFFFFFFF;
  }
  PPCRegister* registers[] = {&ctx_.r3, &ctx_.r4, &ctx_.r5, &ctx_.r6,
                              &ctx_.r7, &ctx_.r8, &ctx_.r9, &ctx_.r10};
  const u64 saved_r1 = ctx_.r1.u64;
  if (args.size() > 8) {
    ctx_.r1.u64 = Alloc(0x1000) + 0x800;
  }
  size_t index = 0;
  for (const u64 value : args) {
    if (index < 8) {
      registers[index]->u64 = value;
    } else {
      Store64(ctx_.r1.u32 + 0x50 + static_cast<u32>((index - 8) * 8), value);
    }
    ++index;
  }
  fn(ctx_, base_);
  ctx_.r1.u64 = saved_r1;
  return ctx_.r3.u32;
}

u32 Caller::Kernel(std::string_view name, std::initializer_list<u64> args) {
  return Call(kernel::ExportModule::kXboxkrnl, name, args);
}

u32 Caller::XAM(std::string_view name, std::initializer_list<u64> args) {
  return Call(kernel::ExportModule::kXAM, name, args);
}

u32 Caller::Alloc(u32 size) {
  auto* memory = &kernel::GetAddressSpace(runtime_);
  const u32 address = memory->Alloc(size);
  std::memset(memory->TranslateVirtual(address), 0, size);
  return address;
}

u32 Caller::Load32(u32 address) const {
  return *kernel::GetAddressSpace(runtime_).TranslateVirtual<const be_u32*>(address);
}

u32 Caller::LoadAcquire32(u32 address) const {
  return kernel::GetAddressSpace(runtime_).TranslateVirtual<const be_u32*>(address)->Load(
      std::memory_order_acquire);
}

u8 Caller::Load8(u32 address) const {
  return *kernel::GetAddressSpace(runtime_).TranslateVirtual<u8*>(address);
}

void Caller::Store32(u32 address, u32 value) {
  *kernel::GetAddressSpace(runtime_).TranslateVirtual<be_u32*>(address) = value;
}

u32 Caller::AllocString(std::string_view text) {
  const u32 address = Alloc(static_cast<u32>(text.size()) + 1);
  std::memcpy(kernel::GetAddressSpace(runtime_).TranslateVirtual(address), text.data(),
              text.size());
  return address;
}

void Caller::Store64(u32 address, u64 value) {
  *kernel::GetAddressSpace(runtime_).TranslateVirtual<be_u64*>(address) = value;
}

u32 Caller::AllocQuad(i64 value) {
  const u32 address = Alloc(8);
  Store64(address, static_cast<u64>(value));
  return address;
}

u32 Caller::AllocAttributes(std::string_view name, u32 attributes_field) {
  const u32 text = AllocString(name);
  const u32 ansi = Alloc(8);
  Store32(ansi, (static_cast<u32>(name.size()) << 16) | static_cast<u32>(name.size() + 1));
  Store32(ansi + 4, text);
  const u32 attributes = Alloc(16);
  Store32(attributes + 4, ansi);
  Store32(attributes + 8, attributes_field);
  return attributes;
}

u32 Caller::RegisterBody(std::function<void(Caller&)> body) {
  return PutBody(std::move(body));
}

u32 Caller::Spawn(std::function<void(Caller&)> body, u32 creation_flags) {
  const u32 handle_ptr = Alloc(4);
  const u32 id = PutBody(std::move(body));
  const u32 status =
      Kernel("ExCreateThread", {handle_ptr, 0x10000, 0, 0, start_thunk, id, creation_flags});
  if (status != 0) {
    AddFailure("ExCreateThread returned " + std::to_string(status));
    return 0;
  }
  return Load32(handle_ptr);
}

struct KernelFixture::Impl {
  struct ThreadDrain {
    ThreadDrain() : baseline(platform::detail::GetThreadCount()) {}

    ~ThreadDrain() {
      platform::detail::ShutdownTimerQueue();
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (platform::detail::GetThreadCount() > baseline &&
             std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      CHECK(platform::detail::GetThreadCount() <= baseline);
    }

    u64 baseline;
  };

  Impl(const std::function<void(const std::filesystem::path&)>& populate,
       std::vector<IModule*> providers, std::string audio_driver, std::string ui_driver)
      : app("kernel_fixture", app_root.path, std::move(providers), std::move(audio_driver),
            std::move(ui_driver)),
        tool((ReleaseTestMemory(), BuildTool(app, root.path, populate))) {}

  ThreadDrain drain;
  test::TempFolder root{"rexglue_kernel_fixture_"};
  test::TempFolder app_root{"rexglue_kernel_fixture_app_"};
  FixtureApp app;
  codegen::ToolRuntime tool;
};

KernelFixture::KernelFixture(const std::function<void(const std::filesystem::path&)>& populate,
                             std::vector<IModule*> providers, std::string audio_driver,
                             std::string ui_driver)
    : impl_(std::make_unique<Impl>(populate, std::move(providers), std::move(audio_driver),
                                   std::move(ui_driver))) {
  auto* dispatcher = &kernel::GetFunctionDispatcher(GetRuntime());
  REQUIRE(dispatcher->InitializeFunctionTable(kCodeBase, kCodeSize, kCodeBase, kImageSize,
                                              /*is_entrypoint=*/true));
  Caller::start_thunk = dispatcher->AllocateThunk(&TestStart, 0);
  REQUIRE(Caller::start_thunk != 0);
  kernel::StartDPCQueue(GetRuntime());
}

rex::kernel::TitleRuntime& KernelFixture::GetRuntime() {
  return impl_->tool.GetRuntime();
}

rex::apu::IAudioSystem& KernelFixture::GetAudio() {
  return impl_->app.GetAudio();
}

rex::ui::IUISystem& KernelFixture::GetUI() {
  return impl_->app.GetUI();
}

ui::IUISystemImpl* KernelFixture::GetUIControl() {
  return impl_->app.GetUIControl();
}

bool KernelFixture::Pump() {
  return impl_->app.Pump();
}

const std::filesystem::path& KernelFixture::GetRoot() const {
  return impl_->root.path;
}

KernelFixture::~KernelFixture() {
  try {
    CheckNoFailures();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "KernelFixture teardown failed with %s\n", error.what());
  }
}

void KernelFixture::RunOnGuestThread(const std::function<void(Caller&)>& body,
                                     std::chrono::seconds timeout) {
  auto done = std::make_shared<std::promise<void>>();
  auto finished = done->get_future();
  auto failure = std::make_shared<rex::test::BodyFailure>();

  kernel::ThreadState host_state(0, 0, 0, &kernel::GetAddressSpace(GetRuntime()), &GetRuntime());
  kernel::ThreadState* previous = kernel::ThreadState::Get();
  kernel::ThreadState::Bind(&host_state);

  u8* base = kernel::GetAddressSpace(GetRuntime()).GetVirtualMembase();
  Caller main_caller(*host_state.GetContext(), base, GetRuntime());
  const u32 handle = main_caller.Spawn([body, done, failure](Caller& caller) {
    try {
      body(caller);
    } catch (...) {
      failure->Capture();
    }
    done->set_value();
  });

  const bool finished_in_time = finished.wait_for(timeout) == std::future_status::ready;
  CHECK(finished_in_time);
  CheckNoFailures();
  if (finished_in_time) {
    main_caller.Kernel("NtClose", {handle});
  }
  kernel::ThreadState::Bind(previous);
  if (finished_in_time) {
    failure->Report();
  }
}

void KernelFixture::RunBenchmarkOnGuestThread(const std::function<void(Caller&)>& body) {
  RunOnGuestThread(body, kBenchmarkBodyTimeout);
}

void KernelFixture::RunUntilGuestThreadEnds(const std::function<void(Caller&)>& body) {
  kernel::ThreadState host_state(0, 0, 0, &kernel::GetAddressSpace(GetRuntime()), &GetRuntime());
  kernel::ThreadState* previous = kernel::ThreadState::Get();
  kernel::ThreadState::Bind(&host_state);

  u8* base = kernel::GetAddressSpace(GetRuntime()).GetVirtualMembase();
  Caller main_caller(*host_state.GetContext(), base, GetRuntime());
  const u32 handle = main_caller.Spawn(body);

  constexpr i64 kTwentySeconds = 200000000;
  const bool ended =
      main_caller.Kernel("NtWaitForSingleObjectEx",
                         {handle, 1, 0, main_caller.AllocQuad(-kTwentySeconds)}) == 0;
  CHECK(ended);
  CheckNoFailures();
  if (ended) {
    main_caller.Kernel("NtClose", {handle});
  }
  kernel::ThreadState::Bind(previous);
}

u32 CopyToGuest(Caller& c, std::span<const u8> bytes) {
  const u32 address = c.Alloc(static_cast<u32>(bytes.size()) + 8);
  for (u32 offset = 0; offset < bytes.size(); offset += 4) {
    u8 word[4]{};
    std::memcpy(word, bytes.data() + offset, std::min<size_t>(4, bytes.size() - offset));
    c.Store32(address + offset,
              (u32{word[0]} << 24) | (u32{word[1]} << 16) | (u32{word[2]} << 8) | word[3]);
  }
  return address;
}

u32 PutFilled(Caller& c, u32 size) {
  std::vector<u8> bytes(size);
  for (u32 i = 0; i < size; ++i) {
    bytes[i] = std::array<u8, 4>{0xDE, 0xAD, 0xBE, 0xEF}[i % 4];
  }
  return CopyToGuest(c, bytes);
}

std::vector<u8> ReadBytes(Caller& c, u32 address, u32 size) {
  std::vector<u8> bytes(size);
  for (u32 i = 0; i < size; ++i) {
    bytes[i] = c.Load8(address + i);
  }
  return bytes;
}

std::vector<u8> ParseHex(std::string_view text) {
  std::vector<u8> bytes(text.size() / 2);
  for (size_t i = 0; i < bytes.size(); ++i) {
    bytes[i] = static_cast<u8>(std::stoi(std::string(text.substr(i * 2, 2)), nullptr, 16));
  }
  return bytes;
}

std::string ToHex(std::span<const u8> bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string text;
  for (const u8 byte : bytes) {
    text.push_back(kDigits[byte >> 4]);
    text.push_back(kDigits[byte & 15]);
  }
  return text;
}

void Join(Caller& c, u32 handle) {
  CHECK(c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(-50000000)}) == 0);
  c.Kernel("NtClose", {handle});
}

u64 SystemTime(Caller& c) {
  const u32 time = c.Alloc(8);
  c.Kernel("KeQuerySystemTime", {time});
  return (static_cast<u64>(c.Load32(time)) << 32) | c.Load32(time + 4);
}

}  // namespace rex::test
