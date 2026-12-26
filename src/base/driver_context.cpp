#include "base/driver_context.h"

#include <atomic>

#include <rex/logging/log_category.h>

#include <rex/utility.h>

namespace rex {

AppDriverContext::AppDriverContext(ISettingsRegistry& settings, ILogger& logger)
    : settings_(settings), logger_(logger), init_thread_(std::this_thread::get_id()) {}

ISettingsRegistry& AppDriverContext::GetSettingsRegistry() {
  return settings_;
}

ILogger& AppDriverContext::GetLogger() {
  return logger_;
}

Result<void> AppDriverContext::RunOnUIThread(MoveOnlyFunction<void()> fn) {
  IUIThread* ui = GetUI();
  if (!ui) {
    if (std::this_thread::get_id() != init_thread_) {
      return Err(ErrorCategory::kRuntime, "the app has no UI thread to run the function on");
    }
    fn();
    return Ok();
  }
  if (ui->IsUIThread()) {
    fn();
    return Ok();
  }
  if (!ui->RunSynchronous(std::move(fn))) {
    return Err(ErrorCategory::kRuntime, "the UI system stopped");
  }
  return Ok();
}

void AppDriverContext::PostToUIThread(MoveOnlyFunction<void()> fn) {
  IUIThread* ui = GetUI();
  if (ui && ui->IsUIThread()) {
    fn();
    return;
  }
  PostTask(std::move(fn));
}

bool AppDriverContext::IsUIThread() const {
  IUIThread* ui = GetUI();
  return ui ? ui->IsUIThread() : std::this_thread::get_id() == init_thread_;
}

void AppDriverContext::PostTask(MoveOnlyFunction<void()> fn) {
  if (IUIThread* ui = GetUI()) {
    ui->PostTask(std::move(fn));
    return;
  }
  if (std::this_thread::get_id() == init_thread_) {
    fn();
    return;
  }
  static std::atomic<bool> warned{false};
  if (!warned.exchange(true)) {
    REXLOG_WARN("work posted to the UI thread from another thread is dropped, the app has no UI");
  }
}

bool AppDriverContext::RunSynchronous(MoveOnlyFunction<void()> fn) {
  if (IUIThread* ui = GetUI()) {
    return ui->RunSynchronous(std::move(fn));
  }
  if (std::this_thread::get_id() != init_thread_) {
    return false;
  }
  fn();
  return true;
}

void AppDriverContext::SetUI(IUIThread* ui) {
  std::lock_guard lock(mutex_);
  ui_ = ui;
}

IUIThread* AppDriverContext::GetUI() const {
  std::lock_guard lock(mutex_);
  return ui_;
}

}  // namespace rex
