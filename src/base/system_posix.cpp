#include <cstdio>

#include <rex/platform/process.h>

#include "base/message_box.h"

namespace rex::detail {

void ShowNativeMessageBox(MessageBoxType type, std::string_view message) {
  const char* level = "INFO";
  switch (type) {
    case MessageBoxType::kInfo:
      level = "INFO";
      break;
    case MessageBoxType::kWarning:
      level = "WARNING";
      break;
    case MessageBoxType::kError:
      level = "ERROR";
      break;
  }
  std::fprintf(stderr, "[%s] %.*s\n", level, static_cast<int>(message.size()), message.data());
  std::fflush(stderr);
}

}  // namespace rex::detail
