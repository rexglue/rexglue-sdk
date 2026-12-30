#include <atomic>
#include <csignal>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/platform/process.h>
#include <rex/platform/thread.h>
#include <rex/utility.h>

#include "app/lifecycle.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#else
#include <pthread.h>

#include <memory>
#endif

namespace rex::app {
namespace {

constexpr u64 kRequestedBit = u64{1} << 32;
std::atomic<u64> g_request{0};
std::mutex g_state_mutex;
rex::MoveOnlyFunction<void()> g_wake;
rex::MoveOnlyFunction<bool()> g_title_restart;
const void* g_title_restart_owner = nullptr;
std::optional<std::vector<std::string>> g_restart;
std::function<std::vector<DeclaredModule>()> g_declared_modules;
bool g_reload = false;
bool g_reload_decided = false;
bool g_unloaded = false;
bool g_entry_running = false;
detail::RelaunchFunction g_test_relaunch = nullptr;
bool g_test_can_relaunch = true;
const void* g_init_owner = nullptr;

#if REX_PLATFORM_WIN32
std::atomic<bool> g_teardown_done{false};

BOOL WINAPI ConsoleHandler(DWORD type) {
  switch (type) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
      RequestShutdown(0);
      return TRUE;
    case CTRL_CLOSE_EVENT:
      RequestShutdown(0);
      g_teardown_done.wait(false);
      return TRUE;
    default:
      return FALSE;
  }
}

void ResetTeardown() {
  g_teardown_done = false;
}
#else
struct sigaction g_old_int{};
struct sigaction g_old_term{};
std::jthread g_signal_thread;
std::shared_ptr<std::atomic<bool>> g_signal_stop;
std::atomic<bool> g_forwarding{false};
std::atomic<i32> g_forwarders{0};

sigset_t ShutdownSignals() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  return set;
}

void ForwardSignal(int received) {
  g_forwarders.fetch_add(1);
  if (g_forwarding.load()) {
    pthread_kill(g_signal_thread.native_handle(), received);
  }
  g_forwarders.fetch_sub(1);
}

void ResetTeardown() {}
#endif

}  // namespace

void RequestShutdown(i32 exit_code) {
  const u64 request = kRequestedBit | static_cast<u32>(exit_code);
  u64 expected = 0;
  const bool first = g_request.compare_exchange_strong(expected, request);
  std::lock_guard lock(g_state_mutex);
  if (!first && exit_code != 0 && g_unloaded) {
    g_request.compare_exchange_strong(expected, request);
  }
  if (g_wake) {
    g_wake();
  }
}

void RequestRestart(std::vector<std::string> args) {
  {
    std::lock_guard lock(g_state_mutex);
    g_restart = std::move(args);
    g_reload = false;
  }
  RequestShutdown(0);
}

void RequestReload() {
  {
    std::lock_guard lock(g_state_mutex);
    if (g_reload_decided) {
      return;
    }
    if (!g_restart) {
      g_reload = true;
    }
  }
  RequestShutdown(0);
}

bool RequestTitleRestart() {
  if (IsShutdownRequested()) {
    return false;
  }
  std::lock_guard lock(g_state_mutex);
  return g_title_restart && g_title_restart();
}

bool IsShutdownRequested() {
  return g_request.load() != 0;
}

namespace detail {

#if REX_PLATFORM_WIN32
void InstallSignalHandlers() {
  SetConsoleCtrlHandler(ConsoleHandler, TRUE);
}

void RemoveSignalHandlers() {
  SetConsoleCtrlHandler(ConsoleHandler, FALSE);
}

void FinishTeardown() {
  g_teardown_done = true;
  g_teardown_done.notify_all();
}
#else
void InstallSignalHandlers() {
  const sigset_t set = ShutdownSignals();
  sigset_t old_mask;
  pthread_sigmask(SIG_BLOCK, &set, &old_mask);
  auto stop = std::make_shared<std::atomic<bool>>(false);
  g_signal_thread =
      platform::StartHostThread("Shutdown Signals", [set, stop](const std::stop_token&) {
        for (;;) {
          int received = 0;
          if (sigwait(&set, &received) != 0 || stop->load()) {
            return;
          }
          RequestShutdown(0);
        }
      });
  g_signal_stop = std::move(stop);
  g_forwarding.store(true);
  pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
  struct sigaction action{};
  action.sa_handler = ForwardSignal;
  sigemptyset(&action.sa_mask);
  action.sa_flags = SA_ONSTACK;
  sigaction(SIGINT, &action, &g_old_int);
  sigaction(SIGTERM, &action, &g_old_term);
}

void RemoveSignalHandlers() {
  sigaction(SIGINT, &g_old_int, nullptr);
  sigaction(SIGTERM, &g_old_term, nullptr);
  g_forwarding.store(false);
  while (g_forwarders.load() != 0) {
    std::this_thread::yield();
  }
  if (g_signal_stop) {
    g_signal_stop->store(true);
    // NOLINTNEXTLINE(bugprone-bad-signal-to-kill-thread): SIGTERM wakes sigwait, nothing is killed
    pthread_kill(g_signal_thread.native_handle(), SIGTERM);
    g_signal_thread = {};
    g_signal_stop.reset();
  }
}

void FinishTeardown() {}
#endif

void ResetAppState() {
  g_request.store(0);
  std::lock_guard lock(g_state_mutex);
  g_reload = false;
  g_reload_decided = false;
  g_wake = {};
  g_title_restart = {};
  g_title_restart_owner = nullptr;
  g_restart.reset();
  ResetTeardown();
}

void SetDeclaredModules(std::function<std::vector<DeclaredModule>()> list) {
  std::lock_guard lock(g_state_mutex);
  g_declared_modules = std::move(list);
}

std::vector<DeclaredModule> ListDeclaredModules() {
  std::function<std::vector<DeclaredModule>()> list;
  {
    std::lock_guard lock(g_state_mutex);
    list = g_declared_modules;
  }
  return list ? list() : std::vector<DeclaredModule>();
}

void SetInitOwner(const void* owner) {
  std::lock_guard lock(g_state_mutex);
  g_init_owner = owner;
}

bool HasInitOwner() {
  std::lock_guard lock(g_state_mutex);
  return g_init_owner != nullptr;
}

bool ReleaseInitOwner(const void* owner) {
  std::lock_guard lock(g_state_mutex);
  if (g_init_owner != owner) {
    return false;
  }
  g_init_owner = nullptr;
  return true;
}

void SetTitleRestart(const void* owner, rex::MoveOnlyFunction<bool()> restart) {
  std::lock_guard lock(g_state_mutex);
  g_title_restart = std::move(restart);
  g_title_restart_owner = owner;
}

void ClearTitleRestart(const void* owner) {
  std::lock_guard lock(g_state_mutex);
  if (g_title_restart_owner == owner) {
    g_title_restart = {};
    g_title_restart_owner = nullptr;
  }
}

void SetShutdownWake(rex::MoveOnlyFunction<void()> wake) {
  std::lock_guard lock(g_state_mutex);
  g_wake = std::move(wake);
}

std::optional<i32> GetRequestedExitCode() {
  const u64 request = g_request.load();
  if (request == 0) {
    return std::nullopt;
  }
  return static_cast<i32>(static_cast<u32>(request));
}

std::optional<std::vector<std::string>> TakeRestartArgs() {
  std::lock_guard lock(g_state_mutex);
  auto args = std::move(g_restart);
  g_restart.reset();
  return args;
}

bool DecideReload(bool allowed) {
  std::lock_guard lock(g_state_mutex);
  const u64 request = g_request.load();
  const bool failed_code = request != 0 && static_cast<u32>(request) != 0;
  g_reload_decided = true;
  g_unloaded = allowed && g_reload && !g_restart && !failed_code;
  g_reload = false;
  return g_unloaded;
}

bool IsUnloaded() {
  std::lock_guard lock(g_state_mutex);
  return g_unloaded;
}

bool TakeUnloaded() {
  std::lock_guard lock(g_state_mutex);
  return std::exchange(g_unloaded, false);
}

void ClearUnloaded() {
  std::lock_guard lock(g_state_mutex);
  g_unloaded = false;
}

bool IsEntryRunning() {
  std::lock_guard lock(g_state_mutex);
  return g_entry_running;
}

void SetEntryRunning(bool running) {
  std::lock_guard lock(g_state_mutex);
  g_entry_running = running;
}

void SetRelaunchForTest(RelaunchFunction relaunch, bool can_relaunch) {
  g_test_relaunch = relaunch;
  g_test_can_relaunch = can_relaunch;
}

[[nodiscard]] Result<void> RelaunchProcess(std::span<const std::string> args) {
  return g_test_relaunch ? g_test_relaunch(args) : platform::Relaunch(args);
}

bool CanRelaunchProcess() {
  return g_test_relaunch ? g_test_can_relaunch : platform::CanRelaunch();
}

}  // namespace detail
}  // namespace rex::app
