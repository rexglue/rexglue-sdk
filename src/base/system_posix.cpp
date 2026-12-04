#include <cstdio>

#include <rex/platform/process.h>

#include "base/message_box.h"

namespace rex::detail {

void ShowNativeMessageBox(MessageType type, std::string_view message) {
  const char* level = "INFO";
  switch (type) {
    case MessageType::kInfo:
      level = "INFO";
      break;
    case MessageType::kWarning:
      level = "WARNING";
      break;
    case MessageType::kError:
      level = "ERROR";
      break;
  }
  std::fprintf(stderr, "[%s] %.*s\n", level, static_cast<int>(message.size()), message.data());
  std::fflush(stderr);
}

}  // namespace rex::detail
