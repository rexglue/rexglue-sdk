#include <algorithm>
#include <atomic>
#include <bit>
#include <format>
#include <system_error>

#include <rex/chrono.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/file_system.h>
#include <rex/gpu/graphics_system_impl.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/types/thread.h>
#include <rex/ppc/mmio.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/seh.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/ui/ui_system_impl.h>
#include <rex/xam/achievement_manager.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/language.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/title_exit.h>
#include <rex/setting.h>
#include <rex/kernel/guest_allocator.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/platform/thread.h>

#include <rex/utility.h>

#include "kernel/thread_wait.h"
#include "kernel/title_context.h"
#include "kernel/apu.h"
#include <rex/assert.h>
#include <rex/kernel/object/object.h>
#include <rex/apu/audio_system.h>
#include <rex/kernel/thread_registry.h>
#include "base/settings/settings_control.h"
#include "kernel/thread_wait.h"
#include "kernel/kernel_init.h"
#include "kernel/shim/heap.h"
#include <rex/title.h>
#include <rex/ui/ui_system.h>
#include <rex/path_settings.h>

#include "kernel/rexkernel_module.h"
#include "kernel/dispatcher.h"
#include "kernel/title_state.h"
#include "kernel/module_registry.h"
#include "kernel/notification_broadcaster.h"
#include "kernel/object_table.h"
#include "kernel/thread_registry.h"
#include "kernel/settings_access.h"
#include "kernel/categories.h"
#include <rex/kernel/types/content.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/filesystem/file_system_factory.h>

namespace rex::kernel {

namespace {

rex::Error SetupError(X_STATUS status, std::string message) {
  return {ErrorCategory::kRuntime, std::move(message), static_cast<int>(status)};
}

rex::kernel::XLanguage ResolveUserLanguage(u32 value, rex::ui::IUISystem* ui) {
  if (value == 0) {
    const KernelServices* services = GetKernelServices();
    return ui && services && services->language ? services->language->DetectHostLanguage(*ui)
                                                : rex::kernel::XLanguage::kEnglish;
  }
  const rex::kernel::XLanguage language = rex::kernel::ToXLanguage(value);
  if (language == rex::kernel::XLanguage::kInvalid) {
    REXSYS_WARN("kernel.user_language {} is not a title language, using English", value);
    return rex::kernel::XLanguage::kEnglish;
  }
  return language;
}

/** The title the kernel module serves, from before XAM attaches to after its subsystems end. */
std::atomic<TitleState*> g_serving{nullptr};
std::atomic<ui::IUISystemImpl*> g_ui_control{nullptr};

}  // namespace

TitleState::TitleState(TitleRuntime& owner) : owner_(owner) {}

TitleState::~TitleState() {
  Unload(TitleUnloadReason::kAppStop);
}

void TitleState::ResolveRoots() {
  const TitlePaths& paths = GetTitlePaths();
  game_data_root_ = paths.game_root.Get();
  game_flags_ =
      paths.game_writable.Get() ? filesystem::MountFlags::kWritable : filesystem::MountFlags::kNone;
  game_vfs_overlay_root_ = paths.game_vfs_overlay.Get();
  game_vfs_write_overlay_root_ = paths.game_vfs_write_overlay.Get();
  user_data_root_ = REX_PATHS().user_root.Get();
  update_data_root_ = paths.update_root.Get();
  metadata_root_ = paths.metadata_root.Get();
}

filesystem::IFileSystem* TitleState::GetFileSystem() const {
  return file_system_.get();
}

bool ServeUI(std::chrono::milliseconds timeout) {
  ui::IUISystemImpl* control = g_ui_control.load(std::memory_order_acquire);
  return control && control->RunTasks(timeout);
}

IInterface* TitleState::FindServedInterface(std::string_view name, u32 version) {
  TitleState* state = g_serving.load(std::memory_order_acquire);
  if (!state) {
    return nullptr;
  }
  const auto is = [&](const InterfaceType& type) {
    return type.version == version && name == type.name;
  };
  if (is(IObjectTable::kInterface)) {
    return static_cast<IObjectTable*>(state->object_table_.get());
  }
  if (is(IThreadRegistry::kInterface)) {
    return static_cast<IThreadRegistry*>(state->thread_registry_.get());
  }
  if (is(IModuleRegistry::kInterface)) {
    return static_cast<IModuleRegistry*>(state->module_registry_.get());
  }
  if (is(INotificationBroadcaster::kInterface)) {
    return static_cast<INotificationBroadcaster*>(state->notifier_.get());
  }
  if (is(IOverlappedDispatcher::kInterface)) {
    return static_cast<IOverlappedDispatcher*>(state->dispatcher_.get());
  }
  return nullptr;
}

void TitleState::BeginServing() {
  g_serving.store(this, std::memory_order_release);
  ::rex::detail::ResetAppInterfaces();
}

void TitleState::EndServing() {
  TitleState* self = this;
  g_serving.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  ::rex::detail::ResetAppInterfaces();
}

TitleRuntime* TitleState::GetActive() {
  return detail::g_runtime_slots.runtime.load(std::memory_order_acquire);
}

std::optional<std::filesystem::path> TitleState::FindMetadataPath(
    const std::filesystem::path& relative_path) const {
  if (!metadata_root_.empty()) {
    std::filesystem::path candidate = metadata_root_ / relative_path;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
    return std::nullopt;
  }

  if (game_source_ && game_data_root_.empty()) {
    return std::nullopt;
  }
  const std::filesystem::path candidates[] = {
      game_data_root_ / "metadata" / relative_path,
      game_data_root_.parent_path() / "metadata" / relative_path,
      game_data_root_ / relative_path,
  };
  for (const auto& candidate : candidates) {
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec)) {
      return candidate;
    }
  }
  return std::nullopt;
}

Result<void> TitleState::LoadKernel() {
  if (GetActive() != nullptr) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "another runtime is active"));
  }
  const KernelServices* services = GetKernelServices();
  if (!services) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the kernel module is not running"));
  }
  if (!services->xam || !services->managers) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                          "the rexxam module is not loaded, a title cannot launch without it"));
  }
  ResolveRoots();

  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  rex::InitializeSEH();

  Clock::SetGuestTickFrequency(50000000);
  Clock::SetGuestSystemTimeBase(Clock::GetHostSystemTime());
  Clock::SetGuestTimeScalar(1.0);

  platform::WidenProcessAffinity();
  MeasureWaitSpinBound();

  ui_ = nullptr;
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  memory_ = std::make_unique<kernel::GuestAddressSpace>();
  if (!memory_->Initialize()) {
    return fail(X_STATUS_UNSUCCESSFUL, "memory init failed");
  }
  memory_->SetBudget(rex::kernel::GetRuntimeSettings().title_memory_mb.Get());
  owner_.guest_memory_ = new GuestMemory(*memory_);

  function_dispatcher_ = std::make_unique<kernel::FunctionDispatcher>(memory_.get());

  file_system_ = services->file_system->Create();

  if (auto created = CreateSubsystems(); !created) {
    return fail(X_STATUS_UNSUCCESSFUL, created.error().message);
  }

  io_devices_.clear();

  if (auto initialized = kernel::InitializeKernel(owner_); !initialized) {
    return fail(X_STATUS_UNSUCCESSFUL, initialized.error().message);
  }

  if (game_data_root_.empty() && !game_source_) {
    REXSYS_WARN("TitleRuntime::Load: no game_data_root, the standard mounts are skipped");
  } else {
    const std::filesystem::path cache_root = REX_PATHS().cache_root.Get();
    const std::filesystem::path scratch_root =
        cache_root.empty() ? std::filesystem::path() : cache_root / "game_writes";
    std::vector<filesystem::MountSource> vfs_overlays;
    if (!game_vfs_overlay_root_.empty()) {
      vfs_overlays.push_back({game_vfs_overlay_root_, {}});
    }
    vfs_overlays.insert(vfs_overlays.end(), vfs_overlays_.begin(), vfs_overlays_.end());
    stfs_devices_.Reset();
    if (auto mounted = file_system_->ConfigureStandardMounts(
            {.game_root = game_data_root_,
             .provider = game_source_,
             .vfs_overlays = vfs_overlays,
             .vfs_write_overlay = game_vfs_write_overlay_root_,
             .scratch_root = scratch_root,
             .update_root = update_data_root_,
             .game_flags = game_flags_});
        !mounted) {
      return fail(X_STATUS_UNSUCCESSFUL, mounted.error().message);
    }
  }

  setup_complete_ = true;
  detail::g_runtime_slots.title_mapping.store(&memory_->GetMapping(), std::memory_order_release);
  detail::g_runtime_slots.runtime.store(&owner_, std::memory_order_release);
  if (tool_mode_) {
    REXSYS_DEBUG("Runtime initialized in tool mode (no GPU)");
  }
  return Ok();
}

Result<void> TitleState::AttachSystems(gpu::IGraphicsSystemImpl* graphics, rex::ui::IUISystem* ui,
                                       ui::IUISystemImpl* ui_system_impl,
                                       rex::hid::IInputSystem* input, rex::apu::IAudioSystem* audio,
                                       const VideoMode& video_mode,
                                       std::span<xd3d::DeviceBase* const> devices) {
  if (!setup_complete_ || attached_) {
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the runtime is not loaded or is attached"));
  }
  auto fail = [this](X_STATUS status, std::string_view reason) -> Result<void> {
    Shutdown();
    return Err(SetupError(status, std::string(reason)));
  };

  video_mode_ = video_mode;
  ui_ = ui;
  ui_control_ = ui_system_impl;
  if (ui_control_) {
    g_ui_control.store(ui_control_, std::memory_order_release);
  }
  user_language_ = ResolveUserLanguage(GetKernelSettings().user_language.Get(), ui_);

  xam_->SetTitleLanguage(user_language_);
  xam_->AttachSystems(ui_, input, video_mode_);

  if (!audio) {
    REXAPU_INFO("no audio system is attached, the title gets no audio clients");
  }
  apu_ = std::make_unique<kernel::APU>(owner_, audio);
  if (auto started = apu_->Setup(); !started) {
    REXAPU_WARN("the APU failed to start, audio is disabled, {}", started.error().message);
    apu_.reset();
  }

  title_context_ = std::make_unique<TitleContext>(owner_);
  graphics_ = graphics;
  if (auto attached = AttachDevice(devices); !attached) {
    graphics_ = nullptr;
    return fail(X_STATUS_UNSUCCESSFUL,
                std::format("XD3D device attach failed, {}", attached.error().message));
  }
  if (graphics_) {
    if (auto status = graphics_->AttachTitle(GetTitleInfo(), *title_context_, *title_context_,
                                             *title_context_);
        !status) {
      graphics_ = nullptr;
      return fail(X_STATUS_UNSUCCESSFUL,
                  std::format("graphics attach failed, {}", status.error().message));
    }
    graphics_attached_ = true;
    rex::ppc::AttachMMIO(rex::ppc::MMIOBlock::kGPU, {this, GraphicsReadThunk, GraphicsWriteThunk});
  }
  REXSYS_DEBUG("GPU initialized");

  attached_ = true;
  REXSYS_DEBUG("Runtime initialized successfully");
  return Ok();
}

Result<void> TitleState::AttachDevice(std::span<xd3d::DeviceBase* const> devices) {
  xd3d::DeviceBase* selected = graphics_ ? graphics_->GetXD3DDevice() : nullptr;
  if (selected) {
    if (!devices.empty()) {
      REXSYS_INFO("The XD3D device of a module is not used, the graphics driver has its own");
    }
  } else if (devices.size() > 1) {
    return Err(ErrorCategory::kRuntime,
               std::format("{} modules provide an XD3D device, list only one", devices.size()));
  } else if (!devices.empty()) {
    selected = devices.front();
  } else {
    if (!device_) {
      device_ = std::make_unique<xd3d::DeviceBase>();
    }
    selected = device_.get();
  }
  if (auto attached = selected->AttachTitle(
          {*owner_.guest_memory_, image_ ? &image_->GetImage() : nullptr, graphics_, video_mode_});
      !attached) {
    return attached;
  }
  running_device_ = selected;
  SetRunningDevice(selected);
  return Ok();
}

std::optional<ppc::PPCCallUsage> TitleState::GetCallUsage(PPCFunc* host) const {
  if (func_mappings_ == nullptr || call_usage_ == nullptr || host == nullptr) {
    return std::nullopt;
  }
  for (u32 i = 0; i < slot_count_ && slot_callers_ != nullptr; ++i) {
    if (slot_callers_[i] == host) {
      host = slots_[i].load(std::memory_order_relaxed);
      break;
    }
  }
  for (const PPCFuncMapping* mapping = func_mappings_; mapping->address != 0; ++mapping) {
    if (mapping->host != host) {
      continue;
    }
    for (const ppc::PPCCallUsage* usage = call_usage_; usage->address != 0; ++usage) {
      if (usage->address == mapping->address) {
        return *usage;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

Result<void> TitleState::InstallImage() {
  const rex::ppc::PPCImage& image_info = image_->GetImage();

  codegen_flags_ = image_info.codegen_flags;
  func_mappings_ = image_info.func_mappings;
  call_usage_ = image_info.call_usage;
  slots_ = image_info.slots;
  slot_callers_ = image_info.slot_callers;
  slot_count_ = image_info.slot_count;
  unbound_call_ =
      image_info.unbound_call != nullptr ? image_info.unbound_call : &ppc::ReportUnboundCall;
  if (slots_ != nullptr && image_info.slot_functions != nullptr) {
    for (u32 i = 0; i < slot_count_; ++i) {
      slots_[i].store(image_info.slot_functions[i], std::memory_order_relaxed);
    }
  }
  addresses_ = image_info.addresses;
  address_count_ = image_info.address_count;
  if (addresses_ != nullptr && image_info.address_values != nullptr) {
    for (u32 i = 0; i < address_count_; ++i) {
      addresses_[i]->value.store(image_info.address_values[i], std::memory_order_relaxed);
    }
  }
  if (image_info.recompiled_code) {
    function_dispatcher_->AddRecompiledCode(image_info.recompiled_code());
  }

  if (!function_dispatcher_->InitializeFunctionTable(
          image_info.code_base, image_info.code_size, image_info.image_base, image_info.image_size,
          /*is_entrypoint=*/true, image_info.function_table_base)) {
    Shutdown();
    return Err(SetupError(X_STATUS_UNSUCCESSFUL, "the function table cannot be initialized"));
  }

  if (image_info.func_mappings) {
    int count = 0;
    int duplicates = 0;
    int rejected = 0;
    for (int i = 0; image_info.func_mappings[i].address != 0; ++i) {
      u32 address = static_cast<u32>(image_info.func_mappings[i].address);
      auto* host = image_info.func_mappings[i].host;
      if (!host) {
        continue;
      }
      if (function_dispatcher_->GetFunction(address)) {
        REXSYS_WARN("func_mappings: duplicate guest address {:08X}", address);
        ++duplicates;
      }
      if (!function_dispatcher_->SetFunction(address, host)) {
        ++rejected;
      } else {
        ++count;
      }
    }
    REXSYS_DEBUG("Registered {} recompiled functions ({} duplicates, {} rejected)", count,
                 duplicates, rejected);
    if (rejected > 0) {
      Shutdown();
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("{} func_mappings entries were rejected", rejected)));
    }
  }

  REXSYS_DEBUG("Runtime setup complete (code {:08X} to {:08X}, image {:08X} to {:08X})",
               image_info.code_base, image_info.code_base + image_info.code_size,
               image_info.image_base, image_info.image_base + image_info.image_size);

  const auto& flags = image_info.codegen_flags;
  REXSYS_DEBUG(
      "Codegen config skip_lr={} skip_msr={} ctr={} xer={} cr={} reserved={} "
      "non_argument={} non_volatile={}",
      flags.skip_lr, flags.skip_msr, flags.ctr_as_local, flags.xer_as_local, flags.cr_as_local,
      flags.reserved_as_local, flags.non_argument_as_local, flags.non_volatile_as_local);

  return Ok();
}

u32 TitleState::GraphicsReadThunk(void* context, u32 address) {
  return static_cast<TitleState*>(context)->graphics_->ReadRegister((address & 0xFFFF) / 4);
}

void TitleState::GraphicsWriteThunk(void* context, u32 address, u32 value) {
  static_cast<TitleState*>(context)->graphics_->WriteRegister((address & 0xFFFF) / 4, value);
}

void TitleState::InitializeGPURingBuffer(u32 address, u32 size_log2) {
  if (graphics_) {
    graphics_->InitializeRingBuffer(address, size_log2);
  }
}

void TitleState::EnableGPUReadPointerWriteBack(u32 address, u32 block_size_log2) {
  if (graphics_) {
    graphics_->EnableReadPointerWriteBack(address, block_size_log2);
  }
}

void TitleState::DetachSystems() {
  if (graphics_attached_) {
    rex::ppc::DetachMMIO(rex::ppc::MMIOBlock::kGPU, this);
    graphics_->DetachTitle();
    graphics_attached_ = false;
  }
  if (running_device_) {
    SetRunningDevice(nullptr);
    running_device_->DetachTitle();
    running_device_ = nullptr;
  }
  graphics_ = nullptr;
  if (ui_control_) {
    ui::IUISystemImpl* control = ui_control_;
    g_ui_control.compare_exchange_strong(control, nullptr, std::memory_order_acq_rel);
    ui_control_ = nullptr;
  }
  title_context_.reset();
  if (apu_) {
    apu_->Shutdown();
    apu_.reset();
  }
  if (xam_) {
    xam_->DetachSystems();
  }
  attached_ = false;
}

void TitleState::Shutdown() {
  title_launched_.store(false, std::memory_order_release);
  if (settings_control_) {
    settings_control_->Thaw(SettingMode::kLockedInGame);
    settings_control_ = nullptr;
  }
  rex::ScopeGuard clear_active(rex::MoveOnlyFunction<void()>([this] {
    TitleRuntime* self = &owner_;
    if (detail::g_runtime_slots.runtime.compare_exchange_strong(self, nullptr,
                                                                std::memory_order_acq_rel)) {
      detail::g_runtime_slots.title_mapping.store(nullptr, std::memory_order_release);
    }
  }));
  if (!setup_complete_ && !memory_) {
    return;
  }
  StopThreads();
  title_events_open_ = false;
  const std::vector<ITitleEvents*> title_events = std::move(title_events_);
  title_events_.clear();
  const TitleUnloadReason reason = unload_reason_;
  for (auto receiver = title_events.rbegin(); receiver != title_events.rend(); ++receiver) {
    (*receiver)->OnTitleUnload(owner_, reason);
  }
  const bool finished = load_finished_;
  load_finished_ = false;
  if (finished) {
    rex::MoveOnlyFunction<void()> stopped;
    {
      std::lock_guard lock(title_stopped_mutex_);
      stopped = std::move(title_stopped_callback_);
      title_stopped_callback_ = nullptr;
    }
    if (stopped) {
      stopped();
    }
    clear_active.Reset();
    if (image_) {
      image_->DetachTitle(owner_);
    }
  }
  clear_active.Reset();
  DetachSystems();
  DestroySubsystems();
  EndServing();
  function_dispatcher_.reset();
  if (file_system_) {
    file_system_->Clear();
    file_system_.reset();
  }
  delete owner_.guest_memory_;
  owner_.guest_memory_ = nullptr;
  heap.Shutdown();
  private_heaps.Shutdown();
  fiber_count = 0;
  audio_submit_logs = 0;
  memory_.reset();
  setup_complete_ = false;
  terminating_title_.store(false, std::memory_order_release);
  terminate_claimed_.store(false, std::memory_order_release);
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
    title_exit_reported_ = false;
  }
  {
    std::lock_guard lock(title_stopped_mutex_);
    title_stopped_callback_ = nullptr;
  }
  load_finished_ = false;
  image_ = nullptr;
  func_mappings_ = nullptr;
  call_usage_ = nullptr;
  if (slots_ != nullptr) {
    for (u32 i = 0; i < slot_count_; ++i) {
      slots_[i].store(unbound_call_, std::memory_order_relaxed);
    }
  }
  slots_ = nullptr;
  slot_callers_ = nullptr;
  slot_count_ = 0;
  if (addresses_ != nullptr) {
    for (u32 i = 0; i < address_count_; ++i) {
      addresses_[i]->value.store(0, std::memory_order_relaxed);
    }
  }
  addresses_ = nullptr;
  address_count_ = 0;
  codegen_flags_ = {};
  if (const KernelServices* services = GetKernelServices(); services && services->title_ended) {
    services->title_ended();
  }
}

void TitleState::SetAudioPaused(bool paused) {
  if (apu_) {
    apu_->SetPaused(paused);
  }
}

bool TitleState::IsAudioPaused() const {
  return apu_ && apu_->IsPaused();
}

Result<void> TitleState::LoadXEXImage(const std::string_view module_path) {
  REXSYS_DEBUG("Loading XEX image {}", std::string(module_path));

  const X_HANDLE handle = kernel::ModuleObject::CreateUserModule(owner_);
  if (!handle) {
    return Err(SetupError(X_STATUS_NO_MEMORY, "no module object for the image"));
  }
  auto module = object_table_->Get<kernel::ModuleObject>(handle);
  X_STATUS status = module->LoadFromFile(owner_, module_path);
  if (XFAILED(status)) {
    kernel::CloseOwned(*object_table_, handle);
    return Err(
        SetupError(status, std::format("cannot load {}, status {:08X}", module_path, status)));
  }

  SetExecutableModule(handle);
  XEXOptExecutionInfo* execution_info = nullptr;
  module->GetOptHeader(kXEXHeaderExecutionInfo, &execution_info);
  const u32 media_id = execution_info ? static_cast<u32>(execution_info->media_id) : 0;
  const u32 disc_number = execution_info ? execution_info->disc_number : 0;
  const u32 disc_count = execution_info ? execution_info->disc_count : 0;
  if (image_ != nullptr && image_->GetImage().variant != nullptr) {
    REXSYS_INFO("Variant {}, media ID {:08X}, disc {} of {}", image_->GetImage().variant, media_id,
                disc_number, disc_count);
  }
  REXSYS_DEBUG("  XEX image loaded successfully");
  return Ok();
}

X_HANDLE TitleState::PrepareModuleLaunch() {
  const std::optional<X_HANDLE> executable = module_registry_->GetExecutable();
  if (!executable) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: No executable module loaded");
  }
  auto module = object_table_->Get<kernel::ModuleObject>(*executable);
  if (!module || !module->guest_module->IsExecutable()) {
    REXSYS_FAIL(0, "TitleRuntime::PrepareModuleLaunch: Failed to prepare module");
  }
  SetExecutableModule(*executable);
  REXSYS_DEBUG("Runtime: Preparing module launch...");
  auto thread = std::make_unique<kernel::KernelThread>(owner_, module->user.stack_size, 0,
                                                       module->user.entry_point, 0,
                                                       kernel::kXCreateSuspended, true, true);
  thread->SetName("Main XThread");
  Result<X_HANDLE> launched = thread_registry_->StartKernelThread(std::move(thread));
  if (!launched) {
    REXSYS_FAIL(0, "Could not create launch thread, {:08X}", kernel::ToXStatus(launched));
  }
  if (auto launch_thread = thread_registry_->FindByHandle(*launched)) {
    REXSYS_DEBUG("  Module prepared on thread '{}'", launch_thread->GetName());
  }
  return *launched;
}

IObjectTable& TitleState::GetObjectTable() {
  return *object_table_;
}

IThreadRegistry& TitleState::GetThreadRegistry() {
  return *thread_registry_;
}

WorkspaceHeap& TitleState::GetWorkspace() {
  return *workspace_;
}

Result<u32> TitleState::Allocate(u32 size, bool zero) {
  if (!workspace_) {
    return Err<u32>(ErrorCategory::kRuntime, "the title has no workspace");
  }
  return workspace_->Allocate(size, zero);
}

void TitleState::Free(u32 address) {
  if (workspace_) {
    workspace_->Free(address);
  }
}

IModuleRegistry& TitleState::GetModuleRegistry() {
  return *module_registry_;
}

INotificationBroadcaster& TitleState::GetNotificationBroadcaster() {
  return *notifier_;
}

rex::xam::IContentManager& TitleState::GetContentManager() {
  return xam_managers_->GetContentManager();
}

rex::xam::IAchievementManager& TitleState::GetAchievementManager() {
  return xam_managers_->GetAchievementManager();
}

IOverlappedDispatcher& TitleState::GetOverlappedDispatcher() {
  return *dispatcher_;
}

IDPCQueue& TitleState::GetDPCQueue() {
  return *dispatcher_;
}

rex::ScopeGuard TitleState::OnTitleExit(rex::MoveOnlyFunction<void(TitleExitReason)> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = std::move(callback);
    serial = ++title_exit_serial_;
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(title_exit_mutex_);
    if (title_exit_serial_ == serial) {
      title_exit_callback_ = nullptr;
    }
  });
}

rex::ScopeGuard TitleState::OnTitleStopped(rex::MoveOnlyFunction<void()> callback) {
  u64 serial = 0;
  {
    std::lock_guard lock(title_stopped_mutex_);
    title_stopped_callback_ = std::move(callback);
    serial = ++title_stopped_serial_;
  }
  return rex::ScopeGuard([this, serial] {
    std::lock_guard lock(title_stopped_mutex_);
    if (title_stopped_serial_ == serial) {
      title_stopped_callback_ = nullptr;
    }
  });
}

KernelSettings& TitleState::GetKernelSettings() const {
  const KernelServices* services = GetKernelServices();
  REXSYS_CHECK(services, "the kernel settings exist while the kernel module is connected");
  return *services->kernel_settings;
}

void TitleState::ReportTitleLaunched() {
  if (!settings_control_) {
    const KernelServices* services = GetKernelServices();
    if (services && services->controls) {
      settings_control_ = services->controls->Get<ISettingsRegistryControl>();
      if (settings_control_) {
        settings_control_->Freeze(SettingMode::kLockedInGame);
      }
    }
  }
  title_launched_.store(true, std::memory_order_release);
}

bool TitleState::IsTitleLaunched() const {
  return title_launched_.load(std::memory_order_acquire);
}

void TitleState::ReportTitleExit(TitleExitReason reason) {
  std::lock_guard lock(title_exit_mutex_);
  if (title_exit_reported_) {
    return;
  }
  title_exit_reported_ = true;
  title_launched_.store(false, std::memory_order_release);
  if (title_exit_callback_) {
    title_exit_callback_(reason);
  }
}

Result<void> TitleState::Load() {
  if (setup_complete_) {
    return Err(ErrorCategory::kRuntime, "the title is already loaded");
  }
  auto fail = [this](std::string message) -> Result<void> {
    Shutdown();
    return Err(ErrorCategory::kRuntime, std::move(message));
  };

  tool_mode_ = !selector_;
  if (auto loaded = LoadKernel(); !loaded) {
    return fail(std::format("runtime load failed, {}", loaded.error().message));
  }
  if (!tool_mode_) {
    RecompiledImageQuery query;
    std::string digest_path;
    std::string digest_error;
    if (const std::string entry = GetTitlePaths().entry.Get(); !entry.empty()) {
      const std::string path = std::format("game:\\{}", entry);
      if (GetFileSystem()->GetFileInfo(path)) {
        digest_path = path;
        auto found = GetKernelServices()->file_system->ReadSectionDigest(*file_system_, path);
        if (found) {
          query.section_digest = *found;
        } else {
          digest_error = found.error().message;
        }
      }
    }
    query.digest_error = digest_error;
    auto selected = selector_(query);
    if (!selected) {
      return fail(
          std::format("selecting the recompiled code failed, {}", selected.error().message));
    }
    if (*selected == nullptr) {
      return fail("the image selector returned no recompiled code");
    }
    image_ = *selected;
    const std::array<u8, 0x14>& code_digest = image_->GetImage().section_digest;
    if (image_->GetImage().code_size != 0 && !digest_path.empty() &&
        std::ranges::any_of(code_digest, [](u8 byte) { return byte != 0; })) {
      if (!digest_error.empty()) {
        return fail(
            std::format("the section digest of {} cannot be read, {}", digest_path, digest_error));
      }
      if (query.section_digest != code_digest) {
        return fail(std::format(
            "the game executable {} does not match the recompiled code, its section digest is {} "
            "and the code was built from {}",
            digest_path, ppc::FormatSectionDigest(query.section_digest),
            ppc::FormatSectionDigest(code_digest)));
      }
    }
    if (image_->GetImage().code_size != 0) {
      if (auto installed = InstallImage(); !installed) {
        return fail(std::format("runtime load failed, {}", installed.error().message));
      }
    }
    if (const auto register_modules = image_->GetImage().register_modules) {
      register_modules(GetModuleRegistry());
    }
  }
  const TitlePaths& paths = GetTitlePaths();
  const std::string imports = paths.imports.Get();
  for (size_t start = 0; start < imports.size();) {
    const size_t end = imports.find('|', start);
    const std::string_view candidate =
        std::string_view(imports).substr(start, end == std::string::npos ? end : end - start);
    if (!candidate.empty()) {
      GetModuleRegistry().AddImportCandidate(std::format("game:\\{}", candidate));
    }
    start = end == std::string::npos ? imports.size() : end + 1;
  }
  if (const std::string entry = paths.entry.Get(); !entry.empty()) {
    const std::string image = std::format("game:\\{}", entry);
    if (!GetFileSystem()->GetFileInfo(image)) {
      return fail(std::format("Entrypoint XEX {} was not found", image));
    }
    if (auto loaded = LoadXEXImage(image); !loaded) {
      return fail(std::format("Failed to load XEX ({}), {}", image, loaded.error().message));
    }
  }
  if (image_ && image_->GetImage().shim_heap &&
      !kernel::shim::InitHeap(rex::kernel::GetRuntimeSettings().shim_heap_segment_mb.Get(),
                              GetAddressSpace())) {
    return fail("shim heap initialization failed");
  }
  if (image_) {
    private_heaps.ReadTitleImage(image_->GetImage());
    if (auto attached = image_->AttachTitle(owner_); !attached) {
      return fail(std::format("AttachTitle failed, {}", attached.error().message));
    }
  }
  load_finished_ = true;
  return Ok();
}

Result<void> TitleState::Launch() {
  if (launching_ || unloading_.load()) {
    return Err(ErrorCategory::kRuntime, "the title is launching or unloading");
  }
  if (!IsLoaded() || running_) {
    return Err(ErrorCategory::kRuntime, "the title is not loaded or is running");
  }
  launching_ = true;
  const ScopeGuard launched_guard([this] { launching_ = false; });
  const KernelServices* services = GetKernelServices();
  if (!services || !services->controls) {
    return Err(ErrorCategory::kRuntime, "the kernel was given no controls");
  }
  IInterfaceFactory& controls = *services->controls;
  rex::ui::IUISystem* ui = controls.Get<rex::ui::IUISystem>();
  ui::IUISystemImpl* ui_system_impl = controls.Get<ui::IUISystemImpl>();
  if (!ui || !ui_system_impl) {
    return Err(ErrorCategory::kRuntime, "the app serves no UI system");
  }
  if (!controls.Get<ISettingsRegistryControl>()) {
    return Err(ErrorCategory::kRuntime, "the app serves no settings control");
  }
  rex::hid::IInputSystem* input = controls.Get<rex::hid::IInputSystem>();
  rex::apu::IAudioSystem* audio = controls.Get<rex::apu::IAudioSystem>();
  if (auto attached =
          AttachSystems(controls.Get<gpu::IGraphicsSystemImpl>(), ui, ui_system_impl, input, audio,
                        ui->GetVideoMode(), controls.FindAll<xd3d::DeviceBase>());
      !attached) {
    Unload(TitleUnloadReason::kLaunchFailed);
    return Err(ErrorCategory::kRuntime,
               std::format("runtime attach failed, {}", attached.error().message));
  }
  attached_ui_ = ui;
  if (auto attached = ui_system_impl->AttachTitle(GetTitleInfo(), *title_context_); !attached) {
    attached_ui_ = nullptr;
    Unload(TitleUnloadReason::kLaunchFailed);
    return attached;
  }
  title_events_open_ = true;
  for (ITitleEvents* receiver : controls.FindAll<ITitleEvents>()) {
    const Result<void> launched = receiver->OnTitleLaunch(owner_);
    if (!IsLoaded()) {
      return Err(ErrorCategory::kRuntime, "the title was unloaded during the launch");
    }
    if (!launched) {
      Unload(TitleUnloadReason::kLaunchFailed);
      return Err(ErrorCategory::kRuntime,
                 std::format("a module failed the title launch, {}", launched.error().message));
    }
    title_events_.push_back(receiver);
  }

  const X_HANDLE main_thread = PrepareModuleLaunch();
  if (!main_thread) {
    Unload(TitleUnloadReason::kLaunchFailed);
    return Err(ErrorCategory::kRuntime, "the title's main thread could not be created");
  }
  ReportTitleLaunched();
  running_ = true;
  GetThreadRegistry().FindByHandle(main_thread)->Resume();
  monitor_ =
      platform::StartHostThread("Title Monitor", [this, main_thread](const std::stop_token&) {
        GetThreadRegistry().GetObjectWaiter().WaitGuestObject(main_thread, 0, 0, 0, nullptr);
        kernel::CloseOwned(GetObjectTable(), main_thread);
        ReportTitleExit(TitleExitReason::kNormalExit);
      });
  return Ok();
}

Result<void> TitleState::AddTitleEvents(ITitleEvents& events) {
  if (!title_events_open_) {
    return Ok();
  }
  const Result<void> launched = events.OnTitleLaunch(owner_);
  if (launched && title_events_open_) {
    title_events_.push_back(&events);
  }
  return launched;
}

void TitleState::RemoveTitleEvents(ITitleEvents& events) {
  if (std::erase(title_events_, &events) != 0) {
    events.OnTitleUnload(owner_, TitleUnloadReason::kModuleUnload);
  }
}

void TitleState::Unload(TitleUnloadReason reason) {
  REX_ASSERT(!attached_ui_ || attached_ui_->IsUIThread(), "Unload runs on the UI thread");
  if (!setup_complete_ && !memory_) {
    return;
  }
  if (unloading_.exchange(true)) {
    return;
  }
  const ScopeGuard unloaded([this] { unloading_.store(false); });
  unload_reason_ = reason;
  {
    std::lock_guard lock(title_exit_mutex_);
    title_exit_callback_ = nullptr;
  }
  ui::IUISystemImpl* const ui_system_impl = ui_control_;
  if (ui_system_impl) {
    ui_system_impl->SetTitleUnloading(true);
  }
  const ScopeGuard title_stopped([ui_system_impl] {
    if (ui_system_impl) {
      ui_system_impl->SetTitleUnloading(false);
    }
  });
  if (attached_ui_) {
    ui_control_->DetachTitle();
    attached_ui_ = nullptr;
  }
  if (running_ && setup_complete_) {
    TerminateTitle();
  }
  monitor_ = {};
  running_ = false;
  Shutdown();
}

Result<void> TitleState::SetGameSource(std::shared_ptr<filesystem::IFileSystemProvider> source) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "the game source cannot change while a title is loaded");
  }
  game_source_ = std::move(source);
  return Ok();
}

Result<void> TitleState::SetRecompiledImageSelector(RecompiledImageSelector selector) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "the image selector cannot change while a title is loaded");
  }
  selector_ = std::move(selector);
  return Ok();
}

Result<void> TitleState::SetVFSOverlays(std::vector<filesystem::MountSource> overlays) {
  if (IsLoaded()) {
    return Err(ErrorCategory::kRuntime, "VFS overlays cannot change while a title is loaded");
  }
  vfs_overlays_ = std::move(overlays);
  return Ok();
}

bool TitleState::IsLoaded() const {
  return setup_complete_;
}

bool TitleState::IsRunning() const {
  return running_;
}

TitleInfo TitleState::GetTitleInfo() {
  TitleInfo info;
  info.video_mode = video_mode_;
  if (GetModuleRegistry().GetExecutable()) {
    info.title_id = xam_managers_->GetTitleID();
  }
  return info;
}

u32 TitleState::GetTitleID() const {
  return setup_complete_ && module_registry_->GetExecutable() ? xam_managers_->GetTitleID() : 0;
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> TitleState::GetTitleXDBF() const {
  return xam_managers_->GetTitleXDBF();
}

void TitleState::LoadAchievements() {
  std::vector<Achievement> achievements;

  const std::unique_ptr<rex::filesystem::IXDBFTitleData> db = xam_managers_->GetTitleXDBF();
  if (db->IsValid()) {
    const rex::kernel::XLanguage language = db->ResolveLanguage(user_language_);
    for (const auto& entry : db->GetAchievements()) {
      Achievement info;
      info.id = entry.id;
      info.label = db->GetStringTableEntry(language, entry.label_id);
      info.description = db->GetStringTableEntry(language, entry.description_id);
      info.unachieved_description = db->GetStringTableEntry(language, entry.unachieved_id);
      info.image_id = entry.image_id;
      info.gamerscore = entry.gamerscore;
      info.flags = entry.flags;
      achievements.push_back(std::move(info));
    }
  }

  xam_managers_->GetAchievementManager().ReplaceAchievements(std::move(achievements));
  if (auto metadata_path = FindMetadataPath("achievements.toml")) {
    if (auto loaded = xam_managers_->GetAchievementManager().LoadMetadataFile(*metadata_path);
        !loaded) {
      REXSYS_WARN("achievements metadata {} ignored, {}", rex::string::PathToUTF8(*metadata_path),
                  loaded.error().message);
    }
  }

  const auto user_root = user_data_root_;
  if (!user_root.empty()) {
    xam_managers_->GetAchievementManager().LoadUnlockStateFrom(user_root,
                                                               xam_managers_->GetTitleID());
  }
}

Result<void> TitleState::CreateXAM() {
  std::filesystem::path user_data_root = user_data_root_;
  if (!user_data_root.empty()) {
    std::error_code ec;
    user_data_root = std::filesystem::absolute(user_data_root, ec);
    if (ec) {
      return Err(SetupError(X_STATUS_UNSUCCESSFUL,
                            std::format("user data root cannot be resolved, {}", ec.message())));
    }
  }
  xam_ = GetKernelServices()->xam;
  xam_managers_ = GetKernelServices()->managers;
  if (auto attached = xam_->AttachTitle(rex::xam::XAMKernelInterfaces{
          .exit = *this,
          .debug = *this,
          .heap = *memory_,
          .workspace = *this,
          .file_system = *file_system_,
          .file_system_factory = *GetKernelServices()->file_system,
          .membase = memory_->GetMembase(),
          .user_data_root = std::move(user_data_root),
      });
      !attached) {
    return attached;
  }
  xam_->SetTitleLanguage(user_language_);
  return {};
}

void TitleState::ReleaseXAMApps() {
  if (xam_) {
    xam_->DestroyApps();
  }
}

void TitleState::DestroyXAM() {
  if (xam_) {
    xam_->DetachTitle();
    xam_ = nullptr;
    xam_managers_ = nullptr;
  }
}

}  // namespace rex::kernel
