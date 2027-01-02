/**
 * @file        kernel/title_runtime.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 * @remarks     Based on Xenia emulator.h/cc
 */

#pragma once

#include <array>
#include <memory>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/utility.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/heap.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/kernel/types/content.h>
#include <rex/types.h>
#include <rex/result.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_debug_output.h>

struct PPCFuncMapping;

namespace rex {
namespace filesystem {
class IFileSystem;
class IFileSystemProvider;
class IXDBFTitleData;
struct MountSource;
}  // namespace filesystem
}  // namespace rex

namespace rex::kernel {

class TitleRuntime;
class TitlePaths;
class RuntimeSettings;
class KernelSettings;
class TitleContext;
class IRecompiledImage;

class APU;
class FunctionDispatcher;
class ObjectTable;
class ThreadRegistry;
class ModuleRegistry;
class NotificationBroadcaster;
class Dispatcher;
class WorkspaceHeap;
class GuestAddressSpace;
class ISystemHeap;
class ITitleWorkspace;
class IObjectTable;
class IThreadRegistry;
class IModuleRegistry;
class INotificationBroadcaster;
class IDPCQueue;
class IOverlappedDispatcher;
class TitleState;

}  // namespace rex::kernel

namespace rex::xam {
class ContentManager;
class AchievementManager;
class XAMAppManager;
class UserProfile;
class IContentManager;
class IAchievementManager;
}  // namespace rex::xam

namespace rex::kernel {

/** What Load knows about the game when it selects the recompiled code. */
struct RecompiledImageQuery {
  /** Section digest of the game executable, all 0 when it is missing or has none. */
  std::array<u8, 0x14> section_digest{};
  /** The text of the error that stopped the read of the digest, empty when it worked or the file is
   * missing. */
  std::string digest_error;
};

/** Returns the recompiled code that Load loads for a game. */
using RecompiledImageSelector =
    rex::MoveOnlyFunction<Result<IRecompiledImage*>(const RecompiledImageQuery& query)>;

/**
 * Load maps guest memory, selects the recompiled code and reads the image. Launch attaches the
 * title to the graphics, UI, input and audio systems of an App and starts the main thread. Unload
 * undoes both, so Load and Launch may run again. Tools call Load only. Only one TitleRuntime is
 * loaded at a time.
 *
 * The service accessors are valid from Load until Unload.
 */
class TitleRuntime final : public rex::NonCopyable {
 public:
  /** Creates an unloaded runtime with no image selector. */
  REX_KERNEL_API TitleRuntime();

  /** Unloads a loaded title with TitleUnloadReason::kAppStop. */
  REX_KERNEL_API ~TitleRuntime();

  /**
   * Maps guest memory and loads default.xex, its modules, and its content and achievement data.
   *
   * @return Ok, or an error. Nothing stays mapped on an error.
   */
  [[nodiscard]] REX_KERNEL_API Result<void> Load();

  /**
   * Attaches the title to the graphics, UI, input and audio systems of the app, calls OnTitleLaunch
   * of every module that serves ITitleEvents, freezes the settings that cannot change after launch
   * and starts the main thread.
   *
   * @return Ok, or an error. A launch that fails after it began to attach the systems leaves the
   *         runtime unloaded, with TitleUnloadReason::kLaunchFailed unless a module unloaded it
   *         inside OnTitleLaunch. An earlier error changes nothing, such as the error of a Launch
   *         that runs during a Launch or an Unload of the runtime.
   */
  [[nodiscard]] REX_KERNEL_API Result<void> Launch();

  /**
   * Ends every guest thread, calls OnTitleUnload of the modules that got OnTitleLaunch, saves
   * content and frees guest memory. Does nothing when not loaded and when called during an Unload
   * of the runtime. After Launch it must run on the UI thread.
   *
   * @param reason Why the title unloads.
   */
  REX_KERNEL_API void Unload(TitleUnloadReason reason);

  /**
   * Sets the file tree that Load mounts as the game. It replaces title.game_root, which Load then
   * does not read.
   *
   * @param source The file tree, or null to mount title.game_root.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] REX_KERNEL_API Result<void> SetGameSource(
      std::shared_ptr<filesystem::IFileSystemProvider> source);

  /**
   * Sets the VFS overlays that Load lays over the game, first wins. The folder of
   * title.game_vfs_overlay, when set, sits above them.
   *
   * @param overlays The sources, empty for none.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] REX_KERNEL_API Result<void> SetVFSOverlays(
      std::vector<filesystem::MountSource> overlays);

  /**
   * Sets the function that Load calls to select the recompiled code. A runtime with no selector
   * loads in tool mode, with no function table.
   *
   * @param selector The function, or null for tool mode.
   * @return Ok, or kRuntime while a title is loaded.
   */
  [[nodiscard]] REX_KERNEL_API Result<void> SetRecompiledImageSelector(
      RecompiledImageSelector selector);

  /**
   * @return True between Load and Unload.
   */
  REX_KERNEL_API bool IsLoaded() const;

  /**
   * @return True between Launch and Unload.
   */
  REX_KERNEL_API bool IsRunning() const;

  /**
   * @return The ID from the image, 0 when no title or no executable is loaded.
   */
  REX_KERNEL_API u32 GetTitleID() const;

  /**
   * Returns the XDBF data of the executable, which reports invalid when the executable has no XDBF
   * section.
   */
  [[nodiscard]] REX_KERNEL_API std::unique_ptr<rex::filesystem::IXDBFTitleData> GetTitleXDBF()
      const;

  /** Returns the language the kernel reports. English before Load. */
  REX_KERNEL_API rex::kernel::XLanguage GetUserLanguage() const;

  /**
   * Parks or resumes the audio worker and the XMA decoder.
   *
   * @param paused True to park.
   */
  REX_KERNEL_API void SetAudioPaused(bool paused);

  REX_KERNEL_API bool IsAudioPaused() const;

  /**
   * Sets the function called on the thread that exited the title.
   *
   * @param callback Function receiving the reason. A new callback replaces the earlier one.
   * @return The guard. Destroying it removes the callback. It must not be destroyed from inside
   *         the callback.
   */
  [[nodiscard]] REX_KERNEL_API rex::ScopeGuard OnTitleExit(
      rex::MoveOnlyFunction<void(TitleExitReason)> callback);

  /**
   * Sets the function Unload calls after every guest thread has stopped and the modules that serve
   * ITitleEvents got OnTitleUnload, before the drivers detach and guest memory is freed. It runs on
   * the thread that called Unload. Guest memory is mapped and the service accessors work in it.
   * Unload removes it after the call. A failed Load does not call it.
   *
   * @param callback The function. A new callback replaces the earlier one.
   * @return The guard. Destroying it removes the callback.
   */
  [[nodiscard]] REX_KERNEL_API rex::ScopeGuard OnTitleStopped(
      rex::MoveOnlyFunction<void()> callback);

  GuestMemory& GetGuestMemory() const { return *guest_memory_; }

  REX_KERNEL_API kernel::IModuleRegistry& GetModuleRegistry();

  REX_KERNEL_API rex::xam::IContentManager& GetContentManager();

  REX_KERNEL_API rex::xam::IAchievementManager& GetAchievementManager();

  REX_KERNEL_API kernel::IObjectTable& GetObjectTable();

  REX_KERNEL_API kernel::IThreadRegistry& GetThreadRegistry();

  REX_KERNEL_API kernel::ISystemHeap& GetSystemHeap();

  REX_KERNEL_API kernel::ITitleWorkspace& GetTitleWorkspace();

  /** Returns the host base of the title guest memory. It is valid from Load until Unload. */
  REX_KERNEL_API rex::memory::GuestMembase GetMembase();

  REX_KERNEL_API kernel::ITitleExit& GetTitleExit();

  /**
   * Returns the output that logs the debug text of the title as lines.
   *
   * @return The output, valid from Load until Unload.
   */
  REX_KERNEL_API kernel::ITitleDebugOutput& GetDebugOutput();

  REX_KERNEL_API kernel::INotificationBroadcaster& GetNotificationBroadcaster();

  REX_KERNEL_API filesystem::IFileSystem& GetFileSystem();

  /**
   * Finds the recompiled function registered at a guest address.
   *
   * @return The function, valid from Load until Unload, or kNotFound when none is registered at
   *         the address.
   */
  [[nodiscard]] REX_KERNEL_API Result<::PPCFunc*> FindFunction(u32 address) const;

  /**
   * Gives a host function a guest address in the thunk pool after the executable's code, so guest
   * code can call it through a function pointer.
   *
   * @return The address, valid from Load until Unload, or kRuntime when no thunk could be
   *         allocated, such as before Load or with the pool full.
   */
  [[nodiscard]] REX_KERNEL_API Result<u32> AllocateThunk(::PPCFunc* func);

  /**
   * @return The settings, scope "title".
   */
  REX_KERNEL_API TitlePaths& GetTitlePaths();

  /**
   * @return The settings, scope "runtime".
   */
  REX_KERNEL_API RuntimeSettings& GetRuntimeSettings();

  /**
   * @return The settings, scope "kernel".
   */
  REX_KERNEL_API KernelSettings& GetKernelSettings() const;

  friend TitleState& StateOf(const TitleRuntime& runtime);
  friend class kernel::TitleState;

 private:
  GuestMemory* guest_memory_ = nullptr;
  std::unique_ptr<kernel::TitleState> state_;
};

/**
 * The title launch and unload of every module that serves it. TitleRuntime::Launch calls the
 * modules in start order and TitleRuntime::Unload calls them in reverse order, on the thread that
 * launches or unloads. A module that IModuleManager::Load starts while a title runs gets
 * OnTitleLaunch, and one that IModuleManager::Unload unloads then gets OnTitleUnload, both on the
 * UI thread while guest threads run. Derive TitleEvents to override only the events a module uses.
 */
REX_DECLARE_INTERFACE(ITitleEvents, 3)
/**
 * Runs in TitleRuntime::Launch after the systems attach and before the main thread starts, or in
 * IModuleManager::Load while a title runs. Guest memory is mapped and REX_RUNTIME() returns the
 * runtime. A Launch from inside it returns an error.
 * An Unload from inside it ends the launch with an error, and the modules launched before get
 * OnTitleUnload with the reason of that Unload.
 *
 * @param title The runtime that launches.
 * @return Ok, or an error that stops the launch, or fails the Load. A stopped launch gives the
 *         modules launched before OnTitleUnload with TitleUnloadReason::kLaunchFailed, and this
 *         module and the modules after it get no call.
 */
  [[nodiscard]] virtual Result<void> OnTitleLaunch(TitleRuntime& title) = 0;

  /**
   * Runs in TitleRuntime::Unload for a module whose OnTitleLaunch returned Ok, after every guest
   * thread has stopped and before the OnTitleStopped function. The UI system has detached the
   * title. Guest memory is mapped and REX_RUNTIME() returns the runtime. A Launch from inside it
   * returns an error, and an Unload from inside it does nothing. With
   * TitleUnloadReason::kModuleUnload it runs in IModuleManager::Unload, and the title keeps
   * running.
   *
   * @param title The runtime that unloads.
   * @param reason Why the title unloads.
   */
  virtual void OnTitleUnload(TitleRuntime& title, TitleUnloadReason reason) = 0;
};

/** An ITitleEvents whose events do nothing. A module overrides the events it uses. */
class TitleEvents : public ITitleEvents {
 public:
  [[nodiscard]] Result<void> OnTitleLaunch(TitleRuntime&) override { return Ok(); }
  void OnTitleUnload(TitleRuntime&, TitleUnloadReason) override {}
};

/**
 * Returns the runtime of the process, from any thread, null before Load completes and from the
 * image DetachTitle of Shutdown on.
 *
 * Valid only until the title stopped callback of Shutdown returns. The call does not keep the
 * runtime alive. Unlike GetCurrentRuntime(), it needs no title or worker thread and never aborts.
 */
[[nodiscard]] inline TitleRuntime* GetProcessRuntime() {
  return detail::GetKeptRuntimeSlots().runtime.load(std::memory_order_acquire);
}

#define REX_RUNTIME() ::rex::kernel::GetProcessRuntime()

namespace detail {

[[nodiscard]] inline GuestMemory* GetProcessGuestMemory() {
  TitleRuntime* runtime = GetProcessRuntime();
  return runtime ? &runtime->GetGuestMemory() : nullptr;
}

}  // namespace detail

/** The guest memory of the process runtime, null when there is no runtime. */
#define REX_GUEST_MEMORY() ::rex::kernel::detail::GetProcessGuestMemory()

}  // namespace rex::kernel
