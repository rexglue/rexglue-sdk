#include "gpu/graphics_system.h"

#include <algorithm>
#include <chrono>
#include <format>

#include <rex/chrono.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/thread.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/xenos/register.h>
#include <rex/utility.h>

#include "gpu/graphics_state.h"
#include "gpu/vblank_pacing.h"

namespace rex::gpu {

namespace {

constexpr auto kStatsWindow = std::chrono::seconds(1);

}  // namespace

rex::gpu::GraphicsSettings::GraphicsSettings() : SettingOwner("gpu") {}

GraphicsSystem::GraphicsSystem() : state_(std::make_unique<State>(*this)) {}

GraphicsSystem::~GraphicsSystem() {
  Stop();
}

bool GraphicsSystem::HasDriver() const {
  return state_->driver != nullptr;
}

std::string GraphicsSystem::GetDriverName() const {
  std::string name = settings_.driver.Get();
  if (name == "any") {
#if REX_PLATFORM_WIN32
    return "xenos-d3d12";
#else
    return "xenos-vulkan";
#endif
  }
  return name;
}

bool GraphicsSystem::HasXenos() const {
  return state_->xenos != nullptr;
}

void GraphicsSystem::ReportFrame() {
  state_->CountFrame();
}

rex::gpu::FrameStats GraphicsSystem::GetFrameStats() const {
  std::lock_guard lock(state_->stats_mutex);
  rex::gpu::FrameStats stats;
  stats.frame_count = state_->frame_count;
  const auto now = std::chrono::steady_clock::now();
  size_t recent = 0;
  std::chrono::steady_clock::time_point first = now;
  std::chrono::steady_clock::time_point last = now;
  for (const auto& time : state_->frame_times) {
    if (now - time > kStatsWindow) {
      continue;
    }
    if (recent == 0) {
      first = time;
    }
    last = time;
    ++recent;
  }
  stats.fps = static_cast<f64>(recent);
  if (recent > 1) {
    stats.frame_time_ms =
        std::chrono::duration<f64, std::milli>(last - first).count() / static_cast<f64>(recent - 1);
  }
  return stats;
}

void GraphicsSystem::State::CountFrame() {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard lock(stats_mutex);
  ++frame_count;
  frame_times.push_back(now);
  while (!frame_times.empty() && now - frame_times.front() > kStatsWindow) {
    frame_times.pop_front();
  }
}

void GraphicsSystem::State::WarnNoXenos(const char* what) {
  if (!warned.exchange(true)) {
    REXGPU_WARN("{} has no Xenos graphics driver to run it", what);
    ++warning_count;
  }
}

u32 GraphicsSystem::State::ReadNullRegister(u32 index) {
  if (memory == nullptr || index >= null_registers.size()) {
    return 0;
  }
  if (const auto fixed = xenos::ReadFixedRegister(index, title_info.video_mode)) {
    return *fixed;
  }
  return null_registers[index].load(std::memory_order_relaxed);
}

void GraphicsSystem::State::WriteNullRegister(u32 index, u32 value) {
  if (index >= null_registers.size()) {
    return;
  }
  null_registers[index].store(value, std::memory_order_relaxed);
  if (index != static_cast<u32>(xenos::Register::CP_RB_WPTR) || memory == nullptr) {
    return;
  }
  const u32 writeback = null_writeback.load(std::memory_order_acquire);
  if (writeback != 0) {
    if (auto stored = memory->StoreRelease32(writeback & 0x1FFFFFFF, value); !stored) {
      static log::OncePerKey<1> write_back_failed_once;
      REXGPU_WARN_ONCE(write_back_failed_once, 0,
                       "the read pointer write back to {:08X} failed, {}", writeback & 0x1FFFFFFF,
                       stored.error().message);
    }
  }
}

void GraphicsSystem::State::ClearTitle() {
  title_info = {};
  memory = nullptr;
  watch = nullptr;
  interrupts = nullptr;
  ring_buffer.reset();
  writeback_block_log2 = 0;
  null_writeback.store(0, std::memory_order_release);
  for (std::atomic<u32>& value : null_registers) {
    value.store(0, std::memory_order_relaxed);
  }
}

void GraphicsSystem::State::VblankLoop(const std::stop_token& stop) {
  const rex::gpu::GraphicsSettings& settings = owner.GetSettings();
  const f64 refresh_rate_hz = std::max(1.0, static_cast<f64>(title_info.video_mode.refresh_rate));
  const u64 guest_tick_frequency = Clock::GetGuestTickFrequency();
  const u64 no_vsync_interval_ticks = std::max(static_cast<u64>(1), guest_tick_frequency / 1000);
  const f64 nanoseconds_per_tick = 1e9 / static_cast<f64>(guest_tick_frequency);
  constexpr std::chrono::milliseconds kLongestSleep{50};
  u64 last_frame_time = Clock::QueryGuestTickCount();
  u64 scheduled_interval = 0;
  while (!stop.stop_requested()) {
    const u64 interval_ticks = settings.vsync.Get()
                                   ? GetVblankIntervalTicks(settings.vblank_rate.Get(),
                                                            refresh_rate_hz, guest_tick_frequency)
                                   : no_vsync_interval_ticks;
    ApplyVblankInterval(Clock::QueryGuestTickCount(), last_frame_time, scheduled_interval,
                        interval_ticks);
    DeliverVblanks(
        Clock::QueryGuestTickCount(), last_frame_time, interval_ticks, kMaxVblankCatchUp,
        [this] { driver->OnVBlank(*interrupts); }, [&stop] { return !stop.stop_requested(); });
    const u64 current_time = Clock::QueryGuestTickCount();
    const u64 next_time = last_frame_time + interval_ticks;
    const u64 remaining_ticks = next_time > current_time ? next_time - current_time : 0;
    rex::platform::SleepFor(std::min<std::chrono::nanoseconds>(
        std::chrono::nanoseconds(
            static_cast<i64>(static_cast<f64>(remaining_ticks) * nanoseconds_per_tick)),
        kLongestSleep));
  }
}

void GraphicsSystem::SetUIPump(MoveOnlyFunction<bool(std::chrono::milliseconds)> serve) {
  state_->serve_ui = std::move(serve);
}

Result<void> GraphicsSystem::Start(rex::gpu::IGraphicsDriver* graphics_driver) {
  Stop();
  State& state = *state_;
  state.driver = graphics_driver;
  if (graphics_driver == nullptr) {
    state.xenos = nullptr;
    return {};
  }
  state.xenos = graphics_driver->AsXenos();
  state.present_finished = false;
  state.present_thread = std::jthread([&state](const std::stop_token& stop) {
    state.PresentLoop(stop);
    state.present_finished = true;
  });
  return {};
}

void GraphicsSystem::Stop() {
  State& state = *state_;
  state.vblank_thread.Reset();
  if (state.present_thread.joinable()) {
    state.present_thread.request_stop();
    while (!state.present_finished.load() && state.serve_ui &&
           state.serve_ui(std::chrono::milliseconds{2})) {}
    state.present_thread.join();
  }
  state.driver = nullptr;
  state.xenos = nullptr;
}

Result<void> GraphicsSystem::AttachTitle(const TitleInfo& info, IPhysicalMemory& memory,
                                         IPhysicalWriteWatch& watch, IGuestInterrupts& interrupts) {
  State& state = *state_;
  state.title_info = info;
  state.memory = &memory;
  state.watch = &watch;
  state.interrupts = &interrupts;
  if (state.driver == nullptr) {
    return {};
  }
  if (auto attached = state.driver->AttachTitle(info, memory, watch, interrupts); !attached) {
    state.ClearTitle();
    return attached;
  }
  auto thread = interrupts.StartHostThread(
      "GPU VSync", [&state](const std::stop_token& stop) { state.VblankLoop(stop); });
  if (!thread) {
    state.driver->DetachTitle();
    state.ClearTitle();
    return Err(ErrorCategory::kRuntime,
               std::format("Unable to start the vsync thread, {}", thread.error().message));
  }
  state.vblank_thread = std::move(*thread);
  return {};
}

void GraphicsSystem::DetachTitle() {
  state_->vblank_thread.Reset();
  if (state_->driver != nullptr) {
    state_->driver->DetachTitle();
  }
  state_->ClearTitle();
}

void GraphicsSystem::SetOverlayHook(MoveOnlyFunction<void(IOverlayRenderer&)> hook) {
  std::lock_guard lock(state_->hook_mutex);
  state_->overlay_hook = std::move(hook);
}

void GraphicsSystem::OnSurfaceResized(u32 width, u32 height) {
  std::lock_guard lock(state_->resize_mutex);
  state_->width = width;
  state_->height = height;
  state_->resize_pending = true;
}

void GraphicsSystem::OnNativeWindowChanged(const NativeWindow& window) {
  std::lock_guard lock(state_->resize_mutex);
  state_->window_pending = window;
}

void GraphicsSystem::InitializeRingBuffer(u32 address, u32 size_log2) {
  state_->ring_buffer = {address, size_log2};
  if (state_->xenos == nullptr) {
    if (state_->driver != nullptr) {
      state_->WarnNoXenos("VdInitializeRingBuffer");
    }
    return;
  }
  state_->xenos->InitializeRingBuffer(address, size_log2);
}

void GraphicsSystem::EnableReadPointerWriteBack(u32 address, u32 block_size_log2) {
  state_->writeback_block_log2 = block_size_log2;
  state_->null_writeback.store(address, std::memory_order_release);
  if (state_->xenos != nullptr) {
    state_->xenos->EnableReadPointerWriteBack(address, block_size_log2);
  }
}

u32 GraphicsSystem::ReadRegister(u32 index) {
  if (state_->xenos != nullptr) {
    return state_->xenos->ReadRegister(index);
  }
  return state_->ReadNullRegister(index);
}

void GraphicsSystem::WriteRegister(u32 index, u32 value) {
  if (state_->xenos != nullptr) {
    state_->xenos->WriteRegister(index, value);
  } else {
    state_->WriteNullRegister(index, value);
  }
}

}  // namespace rex::gpu
