/**
 * @file        tests/unit/gpu/vulkan_sampler_memo_test.cpp
 * @brief       Reuse of the Vulkan sampler of a slot within a submission.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/vulkan/sampler_memo.h"

using rex::u32;
using rex::u64;
using rex::gpu::vulkan::CanReuseSampler;

namespace {

int sampler_object;

/** Stands in for VkSampler. */
const void* const kSampler = &sampler_object;
constexpr u32 kParameters = 0x1234;
constexpr u64 kSubmission = 7;

}  // namespace

REX_TEST_CASE("A sampler kept in this submission with the same parameters is reused",
              "[gpu][vulkan]") {
  CHECK(CanReuseSampler(kParameters, kSampler, kSubmission, kParameters, kSubmission, 0));
}

REX_TEST_CASE("A kept sampler is looked up again when anything differs", "[gpu][vulkan]") {
  // Other parameters.
  CHECK_FALSE(CanReuseSampler(kParameters, kSampler, kSubmission, kParameters + 1, kSubmission, 0));
  // Kept in an earlier submission, so it may have been freed.
  CHECK_FALSE(CanReuseSampler(kParameters, kSampler, kSubmission - 1, kParameters, kSubmission, 0));
  // The retry after a sampler overflow needs fresh last usage indices.
  CHECK_FALSE(CanReuseSampler(kParameters, kSampler, kSubmission, kParameters, kSubmission, 1));
  // No sampler was obtained for the slot.
  CHECK_FALSE(CanReuseSampler(kParameters, static_cast<const void*>(nullptr), kSubmission,
                              kParameters, kSubmission, 0));
}
