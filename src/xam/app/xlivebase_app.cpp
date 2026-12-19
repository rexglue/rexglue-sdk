/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include "xam/app/xam_apps.h"
#include <rex/kernel/heap.h>
#include <rex/logging/log_category.h>
#include <rex/memory/virtual_memory.h>
#include "xam/categories.h"
#include <rex/platform/thread.h>
#include <rex/xam/title_lifecycle.h>
#include "xam/stub_log.h"

namespace rex {
namespace xam {

using namespace rex::kernel;
namespace apps {
using namespace rex::kernel;

XLiveBaseApp::XLiveBaseApp(const XAMKernelInterfaces& title) : rex::xam::XAMApplet(title, 0xFC) {}

kernel::X_HRESULT XLiveBaseApp::DispatchMessageSync(u32 message, u32 buffer_ptr,
                                                    u32 buffer_length) {
  auto buffer = membase_.TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x00058004: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REXXAM_DEBUG("XLiveBaseGetLogonId({:08X})", buffer_ptr);
      memory::store<be_u32>(buffer + 0, 1);
      return kernel::X_E_SUCCESS;
    }
    case 0x00058006: {
      REX_ASSERT(!buffer_length || buffer_length == 4);
      REXXAM_DEBUG("XLiveBaseGetNatType({:08X})", buffer_ptr);
      // XONLINE_NAT_OPEN
      memory::store<be_u32>(buffer + 0, 1);
      return kernel::X_E_SUCCESS;
    }
    case 0x00058007: {
      // The buffer holds dwServiceId and a pServiceInfo pointer to XONLINE_SERVICE_INFO.
      REXXAM_DEBUG("CXLiveLogon::GetServiceInfo({:08X}, {:08X})", buffer_ptr, buffer_length);
      // XONLINE_E_LOGON_NO_NETWORK_CONNECTION
      return 0x80151802;
    }
    case 0x0005800E: {
      // XUserMuteListQuery(dwUserIndex, XuidRemoteTalker, pfOnMuteList):
      //   buffer_ptr (arg1)    = { be_u32 user_index, u32 pad, be_u64 xuid, be_u32 out_result }
      //   buffer_length (arg2) = guest pointer to be_u32 pfOnMuteList (BOOL*)
      REXXAM_DEBUG("XUserMuteListQuery({:08X}, {:08X})", buffer_ptr, buffer_length);
      auto is_byte_writable = [this](u32 guest_addr) -> bool {
        size_t region_len = 0;
        memory::PageAccess access = memory::PageAccess::kNoAccess;
        return memory::QueryProtect(membase_.TranslateVirtual(guest_addr), region_len, access) &&
               region_len > 0 &&
               (access == memory::PageAccess::kReadWrite ||
                access == memory::PageAccess::kExecuteReadWrite);
      };
      auto is_u32_writable = [&](u32 guest_addr) -> bool {
        if (!guest_addr || guest_addr > 0xFFFFFFFCu || !membase_.GetBase()) {
          return false;
        }
        const u32 last_byte = guest_addr + static_cast<u32>(sizeof(u32)) - 1;
        if (!title_.heap.IsAddressMapped(guest_addr) || !title_.heap.IsAddressMapped(last_byte)) {
          return false;
        }
        return is_byte_writable(guest_addr) && is_byte_writable(last_byte);
      };
      if (is_u32_writable(buffer_length)) {
        memory::store<be_u32>(membase_.TranslateVirtual(buffer_length), 0);
      }
      if (buffer_ptr && buffer_ptr <= 0xFFFFFFECu && is_u32_writable(buffer_ptr + 16)) {
        memory::store<be_u32>(buffer + 16, 0);
      }
      return kernel::X_E_SUCCESS;
    }
    case 0x00058020: {
      REX_XAM_STUB("CXLiveFriends::Enumerate({:08X}, {:08X})", buffer_ptr, buffer_length);
      return kernel::X_E_FAIL;
    }
    case 0x00058023: {
      REX_XAM_STUB("CXLiveMessaging::XMessageGameInviteGetAcceptedInfo({:08X}, {:08X})", buffer_ptr,
                   buffer_length);
      return kernel::X_E_FAIL;
    }
    case 0x00058046: {
      REX_XAM_STUB("XLiveBaseUnk58046({:08X}, {:08X})", buffer_ptr, buffer_length);
      return kernel::X_E_SUCCESS;
    }
    case 0x00058037: {
      REXXAM_DEBUG("XPresenceInitialize({:08X}, {:08X})", buffer_ptr, buffer_length);
      return kernel::X_E_SUCCESS;
    }
    default:
      break;
  }
  REXXAM_FAIL(kernel::X_E_FAIL,
              "Unimplemented XLIVEBASE message app={:08X}, msg={:08X}, arg1={:08X}, "
              "arg2={:08X}",
              GetAppID(), message, buffer_ptr, buffer_length);
}

}  // namespace apps

}  // namespace xam
}  // namespace rex
