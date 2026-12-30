#include <atomic>

#include <rex/platform/process.h>

#include "base/message_box.h"

namespace rex {
namespace {

std::atomic<detail::MessageBoxFunction> g_test_box{nullptr};

}  // namespace

void ShowMessageBox(MessageBoxType type, std::string_view message) {
  if (const detail::MessageBoxFunction box = g_test_box.load()) {
    box(type, message);
    return;
  }
  detail::ShowNativeMessageBox(type, message);
}

namespace detail {

MessageBoxFunction SetMessageBoxForTest(MessageBoxFunction box) {
  return g_test_box.exchange(box);
}

}  // namespace detail
}  // namespace rex
