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

GraphicsSystem::GraphicsSystem() : state_(std::make_unique<State>(*this)) {}

GraphicsSystem::~GraphicsSystem() {
  DetachDriver();
}

bool GraphicsSystem::HasDriver() const {
  return state_->driver != nullptr;
}

std::string GraphicsSystem::GetDriverName() const {
  return state_->loaded_name.empty() ? std::string("none") : state_->loaded_name;
}

bool GraphicsSystem::IsDeviceLost() const {
  return state_->driver != nullptr && state_->driver->IsDeviceLost();
}

bool GraphicsSystem::RequiresVulkanSurface() const {
  if (state_->loaded_driver != nullptr) {
    return state_->loaded_driver->RequiresVulkanSurface();
  }
#if REX_PLATFORM_WIN32
  return false;
#else
  return true;
#endif
}

void GraphicsSystem::SetLoadedDriver(const rex::gpu::IGraphicsDriver* driver, std::string name) {
  state_->loaded_driver = driver;
  state_->loaded_name = std::move(name);
}

bool GraphicsSystem::HasXenos() const {
  return state_->xenos != nullptr;
}

void GraphicsSystem::CountTitleFrame() {
  state_->CountFrame();
}

void GraphicsSystem::EndTitleFrame() {
  State& state = *state_;
  if (!state.frame_generation) {
    return;
  }
  const u64 generation = ::rex::detail::GetAppInterfaceGeneration();
  if (generation != *state.frame_generation) {
    state.CollectFrameEvents(generation);
  }
  const rex::gpu::FrameInfo frame{state.title_frames.fetch_add(1, std::memory_order_relaxed) + 1};
  for (rex::gpu::IFrameEvents* receiver : state.frame_events) {
    receiver->OnTitleFrame(frame);
  }
}

void GraphicsSystem::SetFrameEventSource(IInterfaceFactory* factory) {
  state_->frame_event_source = factory;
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

void GraphicsSystem::State::CollectFrameEvents(u64 generation) {
  frame_generation = generation;
  frame_events = frame_event_source->FindAll<rex::gpu::IFrameEvents>();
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

void GraphicsSystem::State::ReleaseWindow() {
  if (!window_given) {
    return;
  }
  window_given = false;
  if (auto released = driver->SetSurface(NativeWindow{}); !released) {
    REXGPU_WARN("the graphics driver did not release the window, {}", released.error().message);
  }
}

void GraphicsSystem::State::ClearTitle() {
  title_info = {};
  memory = nullptr;
  watch = nullptr;
  interrupts = nullptr;
  title_uses_driver_device = false;
  refresh_rate.store(0, std::memory_order_relaxed);
  ring_buffer.reset();
  writeback_block_log2 = 0;
  null_writeback.store(0, std::memory_order_release);
  for (std::atomic<u32>& value : null_registers) {
    value.store(0, std::memory_order_relaxed);
  }
}

void GraphicsSystem::State::VblankLoop(const std::stop_token& stop) {
  const rex::gpu::GraphicsSettings& settings = owner.GetSettings();
  const u64 guest_tick_frequency = Clock::GetGuestTickFrequency();
  const f64 nanoseconds_per_tick = 1e9 / static_cast<f64>(guest_tick_frequency);
  constexpr std::chrono::milliseconds kLongestSleep{50};
  u64 last_frame_time = Clock::GetGuestTickCount();
  u64 scheduled_interval = 0;
  while (!stop.stop_requested()) {
    const u32 asked_rate = refresh_rate.load(std::memory_order_relaxed);
    const f64 title_rate_hz = asked_rate != 0
                                  ? static_cast<f64>(asked_rate)
                                  : static_cast<f64>(title_info.video_mode.refresh_rate);
    const u64 interval_ticks =
        GetVblankIntervalTicks(settings.vblank_rate.Get(), title_rate_hz, guest_tick_frequency);
    ApplyVblankInterval(Clock::GetGuestTickCount(), last_frame_time, scheduled_interval,
                        interval_ticks);
    DeliverVblanks(
        Clock::GetGuestTickCount(), last_frame_time, interval_ticks, kMaxVblankCatchUp,
        [this] { driver->OnVBlank(*interrupts); }, [&stop] { return !stop.stop_requested(); });
    const u64 current_time = Clock::GetGuestTickCount();
    const u64 next_time = last_frame_time + interval_ticks;
    const u64 remaining_ticks = next_time > current_time ? next_time - current_time : 0;
    rex::platform::SleepFor(std::min<std::chrono::nanoseconds>(
        std::chrono::nanoseconds(
            static_cast<i64>(static_cast<f64>(remaining_ticks) * nanoseconds_per_tick)),
        kLongestSleep));
  }
}

void GraphicsSystem::SetTaskRunner(MoveOnlyFunction<bool(std::chrono::milliseconds)> serve) {
  state_->serve_ui = std::move(serve);
}

Result<void> GraphicsSystem::State::AttachTitleToDriver() {
  if (auto attached = driver->AttachTitle(title_info, *memory, *watch, *interrupts); !attached) {
    driver->DetachTitle();
    return attached;
  }
  if (xenos != nullptr) {
    if (ring_buffer) {
      xenos->InitializeRingBuffer(ring_buffer->first, ring_buffer->second);
    }
    if (const u32 writeback = null_writeback.load(std::memory_order_acquire); writeback != 0) {
      xenos->EnableReadPointerWriteBack(writeback, writeback_block_log2);
    }
  }
  auto thread = interrupts->StartHostThread(
      "GPU VSync", [this](const std::stop_token& stop) { VblankLoop(stop); });
  if (!thread) {
    driver->DetachTitle();
    return Err(ErrorCategory::kRuntime,
               std::format("Unable to start the vsync thread, {}", thread.error().message));
  }
  vblank_thread = std::move(*thread);
  return {};
}

Result<void> GraphicsSystem::AttachDriver(rex::gpu::IGraphicsDriver& driver) {
  State& state = *state_;
  if (state.memory != nullptr &&
      (state.title_uses_driver_device || driver.GetXD3DDevice() != nullptr)) {
    return Err(ErrorCategory::kRuntime,
               "the XD3D renderer cannot be added or replaced while a title is loaded. Unload the "
               "title first");
  }
  DetachDriver();
  std::optional<NativeWindow> window;
  {
    std::lock_guard lock(state.resize_mutex);
    window = state.window;
    state.window_changed = false;
    state.resize_pending = state.has_size;
  }
  if (window) {
    if (auto surface = driver.SetSurface(*window); !surface) {
      return surface;
    }
    state.window_given = true;
  }
  state.driver = &driver;
  state.xenos = driver.AsXenos();
  if (state.memory != nullptr) {
    if (auto attached = state.AttachTitleToDriver(); !attached) {
      state.ReleaseWindow();
      state.driver = nullptr;
      state.xenos = nullptr;
      return attached;
    }
  }
  state.present_finished = false;
  state.present_thread = std::jthread([&state](const std::stop_token& stop) {
    state.PresentLoop(stop);
    state.present_finished = true;
  });
  return {};
}

void GraphicsSystem::DetachDriver() {
  State& state = *state_;
  if (state.present_thread.joinable()) {
    state.present_thread.request_stop();
    while (!state.present_finished.load() && state.serve_ui &&
           state.serve_ui(std::chrono::milliseconds{2})) {}
    state.present_thread.join();
  }
  if (state.driver != nullptr) {
    std::lock_guard lock(state.hook_mutex);
    if (state.overlay_reset) {
      state.overlay_reset();
    }
  }
  state.vblank_thread.Reset();
  if (state.driver != nullptr) {
    if (state.memory != nullptr) {
      state.driver->DetachTitle();
    }
    state.ReleaseWindow();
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
  state.title_uses_driver_device = GetXD3DDevice() != nullptr;
  if (state.driver != nullptr) {
    if (auto attached = state.AttachTitleToDriver(); !attached) {
      state.ClearTitle();
      return attached;
    }
  }
  state.title_frames.store(0, std::memory_order_relaxed);
  if (state.frame_event_source != nullptr) {
    state.CollectFrameEvents(::rex::detail::GetAppInterfaceGeneration());
  }
  return {};
}

void GraphicsSystem::DetachTitle() {
  state_->vblank_thread.Reset();
  if (state_->driver != nullptr) {
    state_->driver->DetachTitle();
  }
  state_->frame_generation.reset();
  state_->frame_events.clear();
  state_->ClearTitle();
}

void GraphicsSystem::SetOverlayHook(MoveOnlyFunction<void(IOverlayRenderer&)> hook,
                                    MoveOnlyFunction<void()> reset) {
  std::lock_guard lock(state_->hook_mutex);
  state_->overlay_hook = std::move(hook);
  state_->overlay_reset = std::move(reset);
}

void GraphicsSystem::OnSurfaceResized(u32 width, u32 height) {
  std::lock_guard lock(state_->resize_mutex);
  state_->width = width;
  state_->height = height;
  state_->has_size = true;
  state_->resize_pending = true;
}

void GraphicsSystem::OnNativeWindowChanged(const NativeWindow& window) {
  std::lock_guard lock(state_->resize_mutex);
  state_->window = window;
  state_->window_changed = true;
}

kernel::xd3d::DeviceBase* GraphicsSystem::GetXD3DDevice() {
  return state_->driver != nullptr ? state_->driver->GetXD3DDevice() : nullptr;
}

void GraphicsSystem::SetRefreshRate(u32 hz) {
  state_->refresh_rate.store(hz, std::memory_order_relaxed);
}

void GraphicsSystem::InitializeRingBuffer(u32 address, u32 size_log2) {
  state_->ring_buffer = {address, size_log2};
  if (state_->xenos == nullptr) {
    if (state_->driver != nullptr && state_->driver->GetXD3DDevice() == nullptr) {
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
