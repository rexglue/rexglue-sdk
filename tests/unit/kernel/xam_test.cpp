/**
 * @file        tests/unit/kernel/xam_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstring>
#include <memory>
#include <vector>

#include <rex/kernel/types/content.h>
#include <rex/kernel/types/io.h>
#include <rex/kernel/title_runtime.h>
#include <rex/xam/content_manager.h>
#include <rex/xam/user_profile.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/types/status.h>
#include <rex/kernel/object/object_table.h>

#include "kernel_fixture.h"
#include "kernel/title_state.h"
#include "xam/xam_state.h"
#include <atomic>
#include <string>
#include <string_view>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/xboxkrnl.h>
#include <rex/title.h>

using rex::test::Caller;
using rex::test::KernelFixture;

REX_TEST_CASE("XAM: a content resolve reports the content as not found", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 buffer = c.Alloc(260);
    CHECK(c.XAM("XamContentResolve", {0, c.Alloc(0x134), buffer, 260, 0, 0, 0}) ==
          rex::kernel::X_ERROR_NOT_FOUND);
  });
}

REX_TEST_CASE("XAM: a launch with no name ends the title", "[kernel][xam]") {
  KernelFixture fixture;
  rex::kernel::ThreadState host_state(0, 0, 0, StateOf(fixture.GetRuntime()).GetAddressSpace(),
                                      &fixture.GetRuntime());
  rex::kernel::ThreadState* previous = rex::kernel::ThreadState::Get();
  rex::kernel::ThreadState::Bind(&host_state);
  Caller c(*host_state.GetContext(),
           StateOf(fixture.GetRuntime()).GetAddressSpace()->GetVirtualMembase(),
           fixture.GetRuntime());
  c.XAM("XamLoaderLaunchTitle", {0, 0});
  rex::kernel::ThreadState::Bind(previous);
  CHECK(StateOf(fixture.GetRuntime()).IsTerminatingTitle());
}

namespace {
constexpr u32 kKnownSetting = 0x10040003;
constexpr u32 kUnknownSetting = 0x10040FFF;
constexpr u32 kBinarySetting = 0x63E80040;
constexpr u32 kHeaderSize = 8;
constexpr u32 kEntrySize = 40;

u32 ReadProfile(Caller& c, u32 user_index, u32 xuid_count, u32 xuids, u32 setting_count,
                u32 setting_ids, u32 buffer) {
  const u32 size_ptr = c.Alloc(4);
  c.Store32(size_ptr, 0);
  c.XAM("XamUserReadProfileSettings",
        {0, user_index, xuid_count, xuids, setting_count, setting_ids, size_ptr, 0, 0});
  return c.XAM("XamUserReadProfileSettings",
               {0, user_index, xuid_count, xuids, setting_count, setting_ids, size_ptr, buffer, 0});
}
}  // namespace

REX_TEST_CASE("XAM: a profile read writes 1 entry per XUID and setting", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u64 own = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    const u64 other = own + 1;
    const u32 xuids = c.Alloc(16);
    c.Store64(xuids, own);
    c.Store64(xuids + 8, other);
    const u32 setting_ids = c.Alloc(4);
    c.Store32(setting_ids, kKnownSetting);
    const u32 buffer = c.Alloc(0x200);
    REQUIRE(ReadProfile(c, 0, 2, xuids, 1, setting_ids, buffer) == 0);
    CHECK(c.Load32(buffer) == 2);
    const u32 first = buffer + kHeaderSize;
    const u32 second = first + kEntrySize;
    CHECK(c.Load32(first) != 0);
    CHECK(c.Load32(first + 12) == static_cast<u32>(own));
    CHECK(c.Load32(first + 32) == 3);
    CHECK(c.Load32(second) == 0);
    CHECK(c.Load32(second + 12) == static_cast<u32>(other));
    CHECK(c.Load32(second + 16) == kKnownSetting);
    CHECK(c.Load32(second + 32) == 0);
  });
}

REX_TEST_CASE("XAM: a profile read refuses an unknown setting ID", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 setting_ids = c.Alloc(8);
    c.Store32(setting_ids, kKnownSetting);
    c.Store32(setting_ids + 4, kUnknownSetting);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(size_ptr, 0);
    CHECK(c.XAM("XamUserReadProfileSettings", {0, 0, 0, 0, 2, setting_ids, size_ptr, 0, 0}) ==
          rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(c.Load32(size_ptr) == 0);
  });
}

namespace {
u32 CreateSession(Caller& c) {
  const u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.XAM("XamSessionCreateHandle", {handle_ptr}) == 0);
  return c.Load32(handle_ptr);
}

bool HandleResolves(Caller& c, u32 handle) {
  return static_cast<bool>(c.GetRuntime().GetObjectTable().Get(handle));
}
}  // namespace

REX_TEST_CASE("XAM: a session reference holds the session until its dereference", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 session = CreateSession(c);
    const u32 object_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamSessionRefObjByHandle", {session, object_ptr}) == 0);
    const u32 object = c.Load32(object_ptr);
    CHECK(object != 0);
    CHECK(c.Kernel("NtClose", {session}) == 0);
    CHECK_FALSE(HandleResolves(c, session));
    CHECK(static_cast<bool>(c.GetRuntime().GetObjectTable().GetByAddress(object)));
    c.Kernel("ObDereferenceObject", {object});
    CHECK_FALSE(static_cast<bool>(c.GetRuntime().GetObjectTable().GetByAddress(object)));
  });
}

REX_TEST_CASE("XAM: a session dereference and close release the session", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 session = CreateSession(c);
    const u32 object_ptr = c.Alloc(4);
    REQUIRE(c.XAM("XamSessionRefObjByHandle", {session, object_ptr}) == 0);
    c.Kernel("ObDereferenceObject", {c.Load32(object_ptr)});
    CHECK(HandleResolves(c, session));
    CHECK(c.Kernel("NtClose", {session}) == 0);
    CHECK_FALSE(HandleResolves(c, session));
  });
}

REX_TEST_CASE("XAM: a session reference refuses a handle that is not a session", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 object_ptr = c.Alloc(4);
    CHECK(c.XAM("XamSessionRefObjByHandle", {0xF8001234, object_ptr}) ==
          rex::kernel::X_ERROR_INVALID_HANDLE);
    const u32 event_ptr = c.Alloc(4);
    REQUIRE(c.Kernel("NtCreateEvent", {event_ptr, 0, 0, 0}) == 0);
    const u32 event = c.Load32(event_ptr);
    CHECK(c.XAM("XamSessionRefObjByHandle", {event, object_ptr}) ==
          rex::kernel::X_ERROR_INVALID_HANDLE);
    CHECK(c.Kernel("NtClose", {event}) == 0);
  });
}

REX_TEST_CASE("XAM: a binary profile setting of size 0 is stored with no bytes", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kBinaryType = 6;
    const u32 entry = c.Alloc(kEntrySize);
    c.Store32(entry + 16, kBinarySetting);
    c.Store32(entry + 24, kBinaryType << 24);
    c.Store32(entry + 32, 0);
    c.Store32(entry + 36, c.Alloc(4));
    REQUIRE(c.XAM("XamUserWriteProfileSettings", {0, 0, 1, entry, 0}) == 0);

    const u32 setting_ids = c.Alloc(4);
    c.Store32(setting_ids, kBinarySetting);
    const u32 buffer = c.Alloc(0x200);
    REQUIRE(ReadProfile(c, 0, 0, 0, 1, setting_ids, buffer) == 0);
    const u32 first = buffer + kHeaderSize;
    CHECK(c.Load8(first + 24) == kBinaryType);
    CHECK(c.Load32(first + 32) == 0);
  });
}

REX_TEST_CASE("XAM: a profile write stores the type of the setting ID", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kMottoSetting = 0x402C0011;
    constexpr u32 kMottoBytes = 44;
    const u32 entries = c.Alloc(2 * kEntrySize);
    const u32 second = entries + kEntrySize;
    c.Store32(entries + 16, kKnownSetting);
    c.Store32(entries + 32, 7);
    c.Store32(second + 16, kUnknownSetting);

    const u32 setting_ids = c.Alloc(4);
    c.Store32(setting_ids, kKnownSetting);
    const u32 buffer = c.Alloc(0x200);
    const u32 first = buffer + kHeaderSize;
    CHECK(c.XAM("XamUserWriteProfileSettings", {0, 0, 2, entries, 0}) ==
          rex::kernel::X_ERROR_INVALID_PARAMETER);
    REQUIRE(ReadProfile(c, 0, 0, 0, 1, setting_ids, buffer) == 0);
    CHECK(c.Load32(first + 32) == 3);

    const u32 text = c.Alloc(64);
    for (u32 offset = 0; offset < 60; offset += 4) {
      c.Store32(text + offset, 0x00410041);
    }
    c.Store32(second + 16, kMottoSetting);
    c.Store32(second + 32, 62);
    c.Store32(second + 36, text);
    REQUIRE(c.XAM("XamUserWriteProfileSettings", {0, 0, 2, entries, 0}) == 0);
    REQUIRE(ReadProfile(c, 0, 0, 0, 1, setting_ids, buffer) == 0);
    CHECK(c.Load8(first + 24) == 1);
    CHECK(c.Load32(first + 32) == 7);

    c.Store32(setting_ids, kMottoSetting);
    REQUIRE(ReadProfile(c, 0, 0, 0, 1, setting_ids, buffer) == 0);
    CHECK(c.Load32(first + 32) == kMottoBytes);
    CHECK(c.Load32(c.Load32(first + 36) + kMottoBytes - 4) == 0x00410000);
  });
}

REX_TEST_CASE("XAM: a profile read writes no setting data past the space of its ID",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kContextSetting = 0x00000050;
    constexpr u32 kBinaryBytes = 1000;
    constexpr u32 kGuard = 0x12345678;
    const u32 setting_ids = c.Alloc(4);
    const u32 size_ptr = c.Alloc(4);
    const u32 buffer = c.Alloc(0x1000);
    const u32 first = buffer + kHeaderSize;
    const auto read = [&](u32 setting_id, u32 size) {
      c.Store32(setting_ids, setting_id);
      c.Store32(size_ptr, size);
      c.Store32(buffer + size, kGuard);
      REQUIRE(c.XAM("XamUserReadProfileSettings",
                    {0, 0, 0, 0, 1, setting_ids, size_ptr, buffer, 0}) == 0);
      CHECK(c.Load32(buffer + size) == kGuard);
    };

    const u32 entry = c.Alloc(kEntrySize);
    c.Store32(entry + 16, kContextSetting);
    c.Store32(entry + 24, 6u << 24);
    c.Store32(entry + 32, 0x100);
    c.Store32(entry + 36, c.Alloc(0x100));
    REQUIRE(c.XAM("XamUserWriteProfileSettings", {0, 0, 1, entry, 0}) == 0);
    read(kContextSetting, kHeaderSize + kEntrySize);
    CHECK(c.Load8(first + 24) == 0);
    CHECK(c.Load32(first + 32) == 0x100);

    rex::xam::CurrentXAM().GetUserProfile().AddSetting(
        std::make_unique<rex::xam::UserProfile::BinarySetting>(
            kBinarySetting, std::vector<rex::u8>(kBinaryBytes + 200, 0xAB)));
    read(kBinarySetting, kHeaderSize + kEntrySize + kBinaryBytes);
    CHECK(c.Load32(first + 32) == kBinaryBytes);
    CHECK(c.Load32(first + 36) == first + kEntrySize);
    CHECK(c.Load8(first + kEntrySize + kBinaryBytes - 1) == 0xAB);
  });
}

namespace {
constexpr u32 kXAMApp = 0xFE;
constexpr u32 kQueryVolumeDeviceType = 0x00020021;
constexpr u32 kQueryMessageSize = 0x4C;
constexpr u32 kSentinel = 0x5A5A5A5A;

u32 QueryVolumeDeviceType(Caller& c, const char* root, u32 result_ptr) {
  const u32 message = c.Alloc(kQueryMessageSize);
  for (u32 i = 0; root[i] != '\0'; ++i) {
    c.Store32(message + (i & ~3u),
              c.Load32(message + (i & ~3u)) |
                  (static_cast<u32>(static_cast<u8>(root[i])) << (24 - 8 * (i & 3))));
  }
  c.Store32(message + 0x44, result_ptr);
  return c.XAM("XMsgInProcessCall", {kXAMApp, kQueryVolumeDeviceType, message, kQueryMessageSize});
}
}  // namespace

REX_TEST_CASE("XAM: opening content reads the license from the header of the package owner",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kHDD = 1;
    constexpr u32 kOtherTitleId = 0x52455831;
    constexpr u32 kLicense = 5;
    auto& manager = c.GetRuntime().GetContentManager();
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    rex::kernel::XCONTENT_AGGREGATE_DATA data{};
    data.device_id = kHDD;
    data.content_type = rex::kernel::XContentType::kSavedGame;
    std::memcpy(data.file_name_raw, "rexsave", 7);
    data.xuid = xuid;
    data.title_id = kOtherTitleId;
    REQUIRE(manager.CreateContent("save", xuid, data));
    REQUIRE(manager.WriteContentHeaderFile(xuid, data, kLicense));
    REQUIRE(manager.CloseContent("save"));
    auto opened = manager.OpenContent("again", xuid, data);
    REQUIRE(opened);
    CHECK(*opened == kLicense);
  });
}

REX_TEST_CASE("XAM: a new title numbers its content devices from the first again",
              "[kernel][xam]") {
  const auto device_of_first_package = [] {
    std::string device;
    KernelFixture fixture;
    fixture.RunOnGuestThread([&device](Caller& c) {
      constexpr u32 kHDD = 1;
      const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
      rex::kernel::XCONTENT_AGGREGATE_DATA data{};
      data.device_id = kHDD;
      data.content_type = rex::kernel::XContentType::kSavedGame;
      std::memcpy(data.file_name_raw, "rexsave", 7);
      data.xuid = xuid;
      data.title_id = 0x52455831;
      REQUIRE(c.GetRuntime().GetContentManager().CreateContent("save", xuid, data));
      const auto link = c.GetRuntime().GetFileSystem().FindSymbolicLink("save:");
      REQUIRE(link.has_value());
      device = *link;
    });
    return device;
  };
  const std::string first = device_of_first_package();
  const std::string second = device_of_first_package();
  CHECK_FALSE(first.empty());
  CHECK(first == second);
}

REX_TEST_CASE("XAM: the volume device type of a content root is the type of its device",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kHDD = 1;
    constexpr u32 kTitleId = 0x52455831;
    const u64 xuid = rex::xam::CurrentXAM().GetUserProfile().GetXUID();
    rex::kernel::XCONTENT_AGGREGATE_DATA data{};
    data.device_id = kHDD;
    data.content_type = rex::kernel::XContentType::kSavedGame;
    std::memcpy(data.file_name_raw, "rexsave", 7);
    data.xuid = xuid;
    data.title_id = kTitleId;
    REQUIRE(c.GetRuntime().GetContentManager().CreateContent("save", xuid, data));

    const u32 result = c.Alloc(4);
    c.Store32(result, kSentinel);
    CHECK(QueryVolumeDeviceType(c, "save", result) == rex::kernel::X_E_SUCCESS);
    CHECK(c.Load32(result) == kHDD);

    c.Store32(result, kSentinel);
    CHECK(QueryVolumeDeviceType(c, "game", result) == rex::kernel::X_E_INVALIDARG);
    CHECK(c.Load32(result) == kSentinel);
  });
}

namespace xekeys_tests {

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {
constexpr u32 kCertificateSize = 0x1A8;
}

REX_TEST_CASE("xekeys: the console sign export fills a certificate", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 hash = c.Alloc(0x14);
    const u32 certificate = c.Alloc(kCertificateSize);
    for (u32 offset = 0; offset < kCertificateSize; offset += 4) {
      c.Store32(certificate + offset, 0xCDCDCDCD);
    }
    CHECK(c.Kernel("XeKeysConsolePrivateKeySign", {hash, certificate}) == 1);
    CHECK(c.Load32(certificate) == 0x00009301);
    CHECK(c.Load32(certificate + 4) == 0x64E60700);
    CHECK(c.Load32(certificate + 0x18) == 2);
    CHECK(c.Load32(certificate + 0x1C) == 0x02000005);
    CHECK(c.Load32(certificate + 0x20) == 0x01010202);
    CHECK(c.Load32(certificate + 0x24) == 0);
    CHECK(c.Load32(certificate + 0x1A4) == 0);
  });
}

REX_TEST_CASE("xekeys: the console sign export returns 0 for a null output", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 hash = c.Alloc(0x14);
    CHECK(c.Kernel("XeKeysConsolePrivateKeySign", {hash, 0}) == 0);
  });
}

REX_TEST_CASE("xekeys: the console signature verification export accepts a signature",
              "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 buffer = c.Alloc(0x100);
    CHECK(c.Kernel("XeKeysConsoleSignatureVerification", {buffer, buffer, buffer}) == 1);
  });
}

}  // namespace xekeys_tests

using rex::kernel::TitleExitReason;

REX_TEST_CASE("KeBugCheckEx never returns and reports a bug check", "[kernel][bugcheck]") {
  static std::atomic<bool> g_returned;
  static std::atomic<int> g_reported;
  g_returned = false;
  g_reported = -1;
  KernelFixture fixture;
  auto exit_guard = fixture.GetRuntime().OnTitleExit(
      [](rex::kernel::TitleExitReason reason) { g_reported = static_cast<int>(reason); });
  fixture.RunUntilGuestThreadEnds([](Caller& c) {
    c.Kernel("KeBugCheckEx", {0x1234, 1, 2, 3, 4});
    g_returned = true;
  });
  CHECK_FALSE(g_returned);
  CHECK(g_reported == static_cast<int>(rex::kernel::TitleExitReason::kBugCheck));
}

REX_TEST_CASE("KeBugCheck never returns and reports a bug check", "[kernel][bugcheck]") {
  static std::atomic<bool> g_returned;
  static std::atomic<int> g_reported;
  g_returned = false;
  g_reported = -1;
  KernelFixture fixture;
  auto exit_guard = fixture.GetRuntime().OnTitleExit(
      [](rex::kernel::TitleExitReason reason) { g_reported = static_cast<int>(reason); });
  fixture.RunUntilGuestThreadEnds([](Caller& c) {
    c.Kernel("KeBugCheck", {0x1234});
    g_returned = true;
  });
  CHECK_FALSE(g_returned);
  CHECK(g_reported == static_cast<int>(rex::kernel::TitleExitReason::kBugCheck));
}

REX_TEST_CASE("VdQueryVideoMode returns the runtime video mode", "[kernel][video]") {
  rex::test::KernelFixture fixture;
  const rex::VideoMode expected = StateOf(fixture.GetRuntime()).GetVideoMode();
  fixture.RunOnGuestThread([expected](rex::test::Caller&) {
    rex::kernel::X_VIDEO_MODE mode{};
    rex::kernel::xboxkrnl::VdQueryVideoMode(&mode);
    CHECK(static_cast<rex::u32>(mode.display_width) == expected.width);
    CHECK(static_cast<rex::u32>(mode.display_height) == expected.height);
    CHECK(static_cast<f32>(mode.refresh_rate) == expected.refresh_rate);
    CHECK(static_cast<rex::u32>(mode.is_widescreen) == 1);
    CHECK(static_cast<rex::u32>(mode.is_hi_def) == 1);
    CHECK(static_cast<rex::u32>(mode.is_interlaced) == 0);
  });
}

namespace {

u32 PutWide(rex::test::Caller& c, std::u16string_view text) {
  const u32 address = c.Alloc(static_cast<u32>(text.size() + 2) * 2);
  for (size_t i = 0; i < text.size(); i += 2) {
    const u32 high = text[i];
    const u32 low = i + 1 < text.size() ? text[i + 1] : 0;
    c.Store32(address + static_cast<u32>(i) * 2, (high << 16) | low);
  }
  return address;
}

std::u16string ReadWide(rex::test::Caller& c, u32 address) {
  std::u16string text;
  for (;;) {
    const u32 offset = static_cast<u32>(text.size()) * 2;
    const char16_t unit =
        static_cast<char16_t>((c.Load8(address + offset) << 8) | c.Load8(address + offset + 1));
    if (!unit) {
      return text;
    }
    text.push_back(unit);
  }
}

}  // namespace

REX_TEST_CASE("XAM: a resource locator is built from host order names", "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 buffer = c.Alloc(256);
    const u32 container = PutWide(c, u"foo");
    const u32 resource = PutWide(c, u"bar");
    CHECK(c.XAM("XamBuildResourceLocator", {0, container, resource, buffer, 64}) == 0);
    CHECK(ReadWide(c, buffer) == u"file://media:/foo.xzp#bar");
    CHECK(c.XAM("XamBuildResourceLocator", {0x2A, container, resource, buffer, 64}) == 0);
    CHECK(ReadWide(c, buffer) == u"section://2A,foo#bar");
  });
}

REX_TEST_CASE("XAM: the logon title and age group return what an offline console does",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    CHECK(c.XAM("XNetLogonGetTitleID", {5}) == 0);
    const u32 age_group = c.Alloc(4);
    c.Store32(age_group, 0xFFFFFFFFu);
    CHECK(c.XAM("XamUserGetAgeGroup", {0, age_group, 0}) == rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK(c.Load32(age_group) == 0xFFFFFFFFu);
  });
}

REX_TEST_CASE("XAM: XLIVEBASE XUserMuteListQuery clears pfOnMuteList and out_result",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u32 kAppXLiveBase = 0xFC;
    constexpr u32 kMsgUserMuteListQuery = 0x0005800E;

    const u32 req = c.Alloc(20);
    const u32 pf_on_mute_list = c.Alloc(4);
    c.Store32(req + 0, 2);
    c.Store32(req + 4, 0);
    c.Store64(req + 8, 0x0009000012345678ULL);
    c.Store32(req + 16, 0xDEADBEEFu);
    c.Store32(pf_on_mute_list, 0xCAFEBABEu);

    CHECK(c.XAM("XMsgInProcessCall", {kAppXLiveBase, kMsgUserMuteListQuery, req,
                                      pf_on_mute_list}) == rex::kernel::X_E_SUCCESS);
    CHECK(c.Load32(pf_on_mute_list) == 0);
    CHECK(c.Load32(req + 16) == 0);
    CHECK(c.Load32(req + 0) == 2);
    CHECK(c.Load32(req + 8) == 0x00090000u);
    CHECK(c.Load32(req + 12) == 0x12345678u);
  });
}

REX_TEST_CASE("XAM: a profile read refuses more than 16 XUIDs and reports the needed size",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 xuids = c.Alloc(17 * 8);
    const u32 setting_ids = c.Alloc(4);
    c.Store32(setting_ids, kKnownSetting);
    const u32 buffer = c.Alloc(0x400);
    const u32 size_ptr = c.Alloc(4);
    const auto read = [&](u32 xuid_count, u32 size) {
      c.Store32(size_ptr, size);
      return c.XAM("XamUserReadProfileSettings",
                   {0, 0, xuid_count, xuids, 1, setting_ids, size_ptr, buffer, 0});
    };
    CHECK(read(17, 0x400) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(read(0x06666667, 0x400) == rex::kernel::X_ERROR_INVALID_PARAMETER);
    CHECK(read(2, 16) == rex::kernel::X_ERROR_INSUFFICIENT_BUFFER);
    CHECK(c.Load32(size_ptr) == 16);
    CHECK(read(2, 0) == rex::kernel::X_ERROR_INSUFFICIENT_BUFFER);
    CHECK(c.Load32(size_ptr) == kHeaderSize + 2 * kEntrySize);
    CHECK(read(16, 0x400) == rex::kernel::X_ERROR_SUCCESS);
  });
}

REX_TEST_CASE("XAM: a profile call for an absent user fails with an extended error",
              "[kernel][xam]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    auto* const thread = rex::kernel::KernelThread::GetCallingThread();
    const u32 setting_ids = c.Alloc(4);
    c.Store32(setting_ids, kKnownSetting);
    const u32 buffer = c.Alloc(0x400);
    const u32 size_ptr = c.Alloc(4);
    c.Store32(size_ptr, 0x400);
    CHECK(c.XAM("XamUserReadProfileSettings", {0, 1, 0, 0, 1, setting_ids, size_ptr, buffer, 0}) ==
          rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK(thread->GetLastError() == static_cast<u32>(rex::kernel::X_E_NO_SUCH_USER));

    const u32 entry = c.Alloc(kEntrySize);
    c.Store32(entry + 16, kKnownSetting);
    CHECK(c.XAM("XamUserWriteProfileSettings", {0, 1, 1, entry, 0}) ==
          rex::kernel::X_ERROR_FUNCTION_FAILED);
    CHECK(thread->GetLastError() == static_cast<u32>(rex::kernel::X_E_NOTFOUND));
  });
}

REX_TEST_CASE("XAM: an achievement enumerator starts at its offset", "[kernel][xam]") {
  KernelFixture fixture;
  for (u32 id = 1; id <= 3; ++id) {
    rex::Achievement achievement;
    achievement.id = id;
    REQUIRE(
        fixture.GetRuntime().GetAchievementManager().RegisterAchievement(achievement).has_value());
  }
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 size_ptr = c.Alloc(4);
    const u32 handle_ptr = c.Alloc(4);
    const u32 items_ptr = c.Alloc(4);
    const auto create = [&](u32 offset, u32 count) {
      return c.XAM("XamUserCreateAchievementEnumerator",
                   {0, 0, 0, 0, offset, count, size_ptr, handle_ptr});
    };
    CHECK(create(0, 0x10000000) == rex::kernel::X_ERROR_INVALID_PARAMETER);

    REQUIRE(create(2, 3) == rex::kernel::X_ERROR_SUCCESS);
    const u32 buffer = c.Alloc(c.Load32(size_ptr));
    const auto enumerate = [&] {
      return c.XAM("XamEnumerate",
                   {c.Load32(handle_ptr), 0, buffer, c.Load32(size_ptr), items_ptr, 0});
    };
    CHECK(enumerate() == rex::kernel::X_ERROR_SUCCESS);
    CHECK(c.Load32(items_ptr) == 1);
    CHECK(c.Load32(buffer) == 3);
    CHECK(enumerate() == rex::kernel::X_ERROR_NO_MORE_FILES);

    REQUIRE(create(5, 3) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(enumerate() == rex::kernel::X_ERROR_NO_MORE_FILES);
  });
}
