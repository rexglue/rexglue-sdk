#include <rex/kernel/title_runtime.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/runtime_settings.h>
#include <rex/kernel/kernel_settings.h>
#include <rex/kernel/title_exit.h>

#include <format>
#include <mutex>
#include <optional>

#include <rex/logging/log_category.h>
#include <rex/filesystem/file_system.h>
#include <rex/filesystem/xdbf.h>
#include "kernel/categories.h"
#include <rex/kernel/object/object.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/utility.h>
#include "kernel/settings_access.h"
#include "kernel/rexkernel_module.h"
#include "kernel/title_state.h"
#include <rex/kernel/types/content.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/achievement_manager.h>

namespace rex::kernel {

namespace {

[[maybe_unused]] const bool kTagNamed =
    (memory::SetTagName(kernel::kRuntimeMemoryTag, "Runtime"), true);

}  // namespace

TitlePaths::TitlePaths() : SettingOwner("title") {}

RuntimeSettings::RuntimeSettings() : SettingOwner("runtime") {}

KernelSettings::KernelSettings() : SettingOwner("kernel") {}

TitlePaths& GetTitlePaths() {
  static TitlePaths paths;
  return paths;
}

RuntimeSettings& GetRuntimeSettings() {
  static RuntimeSettings settings;
  return settings;
}

TitleRuntime::TitleRuntime() : state_(std::make_unique<kernel::TitleState>(*this)) {}

TitleRuntime::~TitleRuntime() {
  state_->Unload(TitleUnloadReason::kAppStop);
  state_.reset();
}

Result<void> TitleRuntime::SetGameSource(std::shared_ptr<filesystem::IFileSystemProvider> source) {
  return state_->SetGameSource(std::move(source));
}

Result<void> TitleRuntime::SetVFSOverlays(std::vector<filesystem::MountSource> overlays) {
  return state_->SetVFSOverlays(std::move(overlays));
}

Result<void> TitleRuntime::SetRecompiledImageSelector(RecompiledImageSelector selector) {
  return state_->SetRecompiledImageSelector(std::move(selector));
}

Result<void> TitleRuntime::Load() {
  return state_->Load();
}

TitleState& StateOf(const TitleRuntime& runtime) {
  return *runtime.state_;
}

Result<void> TitleRuntime::Launch() {
  return state_->Launch();
}

void TitleRuntime::Unload(TitleUnloadReason reason) {
  state_->Unload(reason);
}

bool TitleRuntime::IsLoaded() const {
  return state_->IsLoaded();
}

bool TitleRuntime::IsRunning() const {
  return state_->IsRunning();
}

u32 TitleRuntime::GetTitleID() const {
  return state_->GetTitleID();
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> TitleRuntime::GetTitleXDBF() const {
  return state_->GetTitleXDBF();
}

rex::kernel::XLanguage TitleRuntime::GetUserLanguage() const {
  return state_->GetUserLanguage();
}

void TitleRuntime::SetAudioPaused(bool paused) {
  state_->SetAudioPaused(paused);
}

bool TitleRuntime::IsAudioPaused() const {
  return state_->IsAudioPaused();
}

rex::ScopeGuard TitleRuntime::OnTitleExit(rex::MoveOnlyFunction<void(TitleExitReason)> callback) {
  return state_->OnTitleExit(std::move(callback));
}

rex::ScopeGuard TitleRuntime::OnTitleStopped(rex::MoveOnlyFunction<void()> callback) {
  return state_->OnTitleStopped(std::move(callback));
}

GuestMemory& TitleRuntime::GetGuestMemory() const {
  return state_->GetGuestMemory();
}

kernel::IModuleRegistry& TitleRuntime::GetModuleRegistry() {
  return state_->GetModuleRegistry();
}

rex::xam::IContentManager& TitleRuntime::GetContentManager() {
  return state_->GetContentManager();
}

rex::xam::IAchievementManager& TitleRuntime::GetAchievementManager() {
  return state_->GetAchievementManager();
}

kernel::IObjectTable& TitleRuntime::GetObjectTable() {
  return state_->GetObjectTable();
}

kernel::IThreadRegistry& TitleRuntime::GetThreadRegistry() {
  return state_->GetThreadRegistry();
}

kernel::ITitleWorkspace& TitleRuntime::GetTitleWorkspace() {
  return state_->GetWorkspace();
}

kernel::ISystemHeap& TitleRuntime::GetSystemHeap() {
  return *state_->GetAddressSpace();
}

rex::memory::GuestMembase TitleRuntime::GetMembase() {
  return state_->GetAddressSpace()->GetMembase();
}

kernel::ITitleExit& TitleRuntime::GetTitleExit() {
  return *state_;
}

kernel::ITitleDebugOutput& TitleRuntime::GetDebugOutput() {
  return *state_;
}

kernel::INotificationBroadcaster& TitleRuntime::GetNotificationBroadcaster() {
  return state_->GetNotificationBroadcaster();
}

filesystem::IFileSystem& TitleRuntime::GetFileSystem() {
  return *state_->GetFileSystem();
}

Result<::PPCFunc*> TitleRuntime::FindFunction(u32 address) const {
  kernel::FunctionDispatcher* dispatcher = state_->GetFunctionDispatcher();
  ::PPCFunc* func = dispatcher ? dispatcher->GetFunction(address) : nullptr;
  if (!func) {
    return Err<::PPCFunc*>(ErrorCategory::kNotFound, std::format("no function at {:08X}", address));
  }
  return func;
}

Result<u32> TitleRuntime::AllocateThunk(::PPCFunc* func) {
  kernel::FunctionDispatcher* dispatcher = state_->GetFunctionDispatcher();
  if (!dispatcher) {
    return Err<u32>(ErrorCategory::kRuntime, "no title is loaded");
  }
  const u32 address = dispatcher->AllocateThunk(func, 0);
  if (address == 0) {
    return Err<u32>(ErrorCategory::kRuntime, "the thunk could not be allocated");
  }
  return address;
}

TitlePaths& TitleRuntime::GetTitlePaths() {
  return rex::kernel::GetTitlePaths();
}

RuntimeSettings& TitleRuntime::GetRuntimeSettings() {
  return rex::kernel::GetRuntimeSettings();
}

KernelSettings& TitleRuntime::GetKernelSettings() const {
  return StateOf(*this).GetKernelSettings();
}

TitleRuntime* GetProcessRuntime() {
  return kernel::TitleState::GetActive();
}

}  // namespace rex::kernel
