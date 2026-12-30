#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <rex/string/text.h>
#include <rex/platform/process.h>

#include "base/message_box.h"

namespace rex::detail {

void ShowNativeMessageBox(MessageBoxType type, std::string_view message) {
  UINT flags = MB_OK | MB_TOPMOST | MB_SETFOREGROUND;
  const wchar_t* title = L"ReXGlue";
  switch (type) {
    case MessageBoxType::kInfo:
      flags |= MB_ICONINFORMATION;
      break;
    case MessageBoxType::kWarning:
      flags |= MB_ICONWARNING;
      break;
    case MessageBoxType::kError:
      flags |= MB_ICONERROR;
      break;
  }
  auto wide = rex::string::ToUTF16(message);
  ::MessageBoxW(nullptr, reinterpret_cast<const wchar_t*>(wide.c_str()), title, flags);
}

}  // namespace rex::detail
