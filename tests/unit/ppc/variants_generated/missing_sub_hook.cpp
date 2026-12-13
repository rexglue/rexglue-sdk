/**
 * @file        tests/unit/ppc/variants_generated/missing_sub_hook.cpp
 * @brief       A hook on an unnamed function must not link in any variant
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ppc/hook.h>
#include <rex/ppc/context.h>

REX_HOOK_RAW(sub_82001000) {
  ctx.r3.u64 = 7;
}

int main() {
  return 0;
}
