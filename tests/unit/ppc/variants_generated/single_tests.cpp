/**
 * @file        tests/unit/ppc/variants_generated/single_tests.cpp
 * @brief       A hook compiled against the tree of a manifest with one variant table
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/ppc/context.h>
#include <rex/ppc/hook.h>
#include <rex/types.h>

extern "C" {
REX_FUNC(global_alpha);
REX_FUNC(__imp__global_alpha);
}

REX_HOOK_RAW(alpha) {
  ctx.r3.u64 = 7;
}

REX_TEST_CASE("A hook in a project with one variant table replaces the function", "[ppc]") {
  PPCContext ctx{};
  global_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == 7);
  ctx.r3.u64 = 0;
  __imp__global_alpha(ctx, nullptr);
  CHECK(ctx.r3.u32 == 1);
}
