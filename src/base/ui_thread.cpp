#include "base/ui_thread.h"

#include <atomic>

#include <rex/logging/log_category.h>

#include <rex/utility.h>

namespace rex {

HostUIThread::HostUIThread() : init_thread_(std::this_thread::get_id()) {}

bool HostUIThread::IsUIThread() const {
  IUIThread* ui = GetUI();
  return ui ? ui->IsUIThread() : std::this_thread::get_id() == init_thread_;
}

void HostUIThread::PostTask(MoveOnlyFunction<void()> fn) {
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

bool HostUIThread::RunSynchronous(MoveOnlyFunction<void()> fn) {
  if (IUIThread* ui = GetUI()) {
    return ui->RunSynchronous(std::move(fn));
  }
  if (std::this_thread::get_id() != init_thread_) {
    return false;
  }
  fn();
  return true;
}

void HostUIThread::SetUI(IUIThread* ui) {
  std::lock_guard lock(mutex_);
  ui_ = ui;
}

IUIThread* HostUIThread::GetUI() const {
  std::lock_guard lock(mutex_);
  return ui_;
}

}  // namespace rex
