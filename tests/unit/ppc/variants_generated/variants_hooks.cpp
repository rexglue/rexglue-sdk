/**
 * @file        tests/unit/ppc/variants_generated/variants_hooks.cpp
 * @brief       Hooks compiled once against the trees of two variants
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/ppc/hook.h>
#include <rex/ppc/context.h>
#include <rex/ppc/midasm.h>
#include <rex/types.h>

REX_HOOK_RAW(alpha) {
  ctx.r3.u64 = 7;
}

REX_DETOUR(beta, u32, (u32 value)) {
  return original(value) + 1000;
}

REX_MIDASM_HOOK(MidStep, (PPCRegister & value)) {
  value.u64 = 42;
}
REX_MIDASM_AT(MidStep, kStepAddress, before, r3);
