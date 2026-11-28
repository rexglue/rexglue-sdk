/**
 * @file        tests/unit/xam/xam_info_test.cpp
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <utility>

#include <rex/kernel/types/status.h>
#include <rex/types.h>

#include "kernel/kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

/** Creates a notification event and returns its handle and its KEVENT's guest address. */
std::pair<rex::u32, rex::u32> NewReferencedEvent(Caller& c) {
  const rex::u32 handle_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("NtCreateEvent", {handle_ptr, 0, 0, 0}) == 0);
  const rex::u32 handle = c.Load32(handle_ptr);
  const rex::u32 object_ptr = c.Alloc(4);
  REQUIRE(c.Kernel("ObReferenceObjectByHandle", {handle, 0, object_ptr}) == 0);
  return {handle, c.Load32(object_ptr)};
}

bool IsSet(Caller& c, rex::u32 handle) {
  return c.Kernel("NtWaitForSingleObjectEx", {handle, 1, 0, c.AllocQuad(0)}) ==
         rex::kernel::X_STATUS_SUCCESS;
}

}  // namespace

REX_TEST_CASE("XamSwapDisc sets the completion event for the running disc", "[xam][disc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto [handle, kevent] = NewReferencedEvent(c);
    // Without an execution info header the title is a single disc title running from disc 1.
    CHECK(c.XAM("XamSwapDisc", {1, kevent, 0}) == rex::kernel::X_ERROR_SUCCESS);
    CHECK(IsSet(c, handle));
    c.Kernel("ObDereferenceObject", {kevent});
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}

REX_TEST_CASE("XamSwapDisc leaves the completion event clear for another disc", "[xam][disc]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const auto [handle, kevent] = NewReferencedEvent(c);
    CHECK(c.XAM("XamSwapDisc", {2, kevent, 0}) == rex::kernel::X_ERROR_SUCCESS);
    CHECK_FALSE(IsSet(c, handle));
    c.Kernel("ObDereferenceObject", {kevent});
    CHECK(c.Kernel("NtClose", {handle}) == 0);
  });
}
