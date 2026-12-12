/**
 * @file        tests/unit/gpu/vulkan_constant_buffer_binding_test.cpp
 * @brief       Rewrites and offset changes of the Vulkan guest constant buffer descriptors.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "gpu/xenos/vulkan/constant_buffer_binding.h"

using rex::u32;
using rex::u64;

namespace {

/** Stands in for VkBuffer. */
using FakeBuffer = u64;
using Bindings = rex::gpu::vulkan::DynamicConstantBindings<FakeBuffer, 5>;

constexpr FakeBuffer kPageA = 0xA000;
constexpr FakeBuffer kPageB = 0xB000;

/** Updates all 5 bindings from page A at offsets 0, 256, 512... and marks the set written. */
void WriteAll(Bindings& bindings) {
  for (u32 i = 0; i < 5; ++i) {
    bindings.Update(i, kPageA, 64, i * 256);
  }
  bindings.MarkWritten();
}

}  // namespace

REX_TEST_CASE("The first constant buffer update after Invalidate rewrites the set",
              "[gpu][vulkan]") {
  Bindings bindings;
  CHECK(bindings.Update(0, kPageA, 64, 0).rewrite);
  WriteAll(bindings);
  bindings.Invalidate();
  // The same inputs as the written set.
  const Bindings::UpdateResult result = bindings.Update(1, kPageA, 64, 256);
  CHECK(result.rewrite);
  CHECK_FALSE(result.offset_changed);
}

REX_TEST_CASE("A new constant buffer offset in the same page only changes the offset",
              "[gpu][vulkan]") {
  Bindings bindings;
  WriteAll(bindings);
  const Bindings::UpdateResult result = bindings.Update(2, kPageA, 64, 4096);
  CHECK_FALSE(result.rewrite);
  CHECK(result.offset_changed);
  const u32* offsets = bindings.GetOffsets();
  CHECK(offsets[0] == 0);
  CHECK(offsets[1] == 256);
  CHECK(offsets[2] == 4096);
  CHECK(offsets[3] == 768);
  CHECK(offsets[4] == 1024);
}

REX_TEST_CASE("An identical constant buffer update changes nothing", "[gpu][vulkan]") {
  Bindings bindings;
  WriteAll(bindings);
  const Bindings::UpdateResult result = bindings.Update(3, kPageA, 64, 768);
  CHECK_FALSE(result.rewrite);
  CHECK_FALSE(result.offset_changed);
}

REX_TEST_CASE("A new constant buffer page or range rewrites the set", "[gpu][vulkan]") {
  Bindings bindings;
  WriteAll(bindings);
  CHECK(bindings.Update(0, kPageB, 64, 0).rewrite);
  WriteAll(bindings);
  const Bindings::UpdateResult new_range = bindings.Update(1, kPageA, 128, 256);
  CHECK(new_range.rewrite);
  CHECK_FALSE(new_range.offset_changed);
}
