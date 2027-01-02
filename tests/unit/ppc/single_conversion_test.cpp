/**
 * @file        tests/unit/ppc/single_conversion_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/ppc/fpu.h>

namespace {

struct Load {
  rex::u32 single;
  rex::u64 loaded;
};

struct Store {
  rex::u64 value;
  rex::u32 stored;
};

/** Results of lfs on the console. */
constexpr Load kLoads[] = {
    {0x00000000, 0x0000000000000000ull}, {0x00000001, 0x36A0000000000000ull},
    {0x00200000, 0x37F0000000000000ull}, {0x00400000, 0x3800000000000000ull},
    {0x007FFFFF, 0x380FFFFFC0000000ull}, {0x00800000, 0x3810000000000000ull},
    {0x3F800000, 0x3FF0000000000000ull}, {0x3F800001, 0x3FF0000020000000ull},
    {0x40490FDB, 0x400921FB60000000ull}, {0x7F7FFFFF, 0x47EFFFFFE0000000ull},
    {0x7F800000, 0x7FF0000000000000ull}, {0x7F800001, 0x7FF0000020000000ull},
    {0x7FA00000, 0x7FF4000000000000ull}, {0x7FC00000, 0x7FF8000000000000ull},
    {0x7FC12345, 0x7FF82468A0000000ull}, {0x80000000, 0x8000000000000000ull},
    {0x80000001, 0xB6A0000000000000ull}, {0x807FFFFF, 0xB80FFFFFC0000000ull},
    {0x80800000, 0xB810000000000000ull}, {0xBF800000, 0xBFF0000000000000ull},
    {0xFF7FFFFF, 0xC7EFFFFFE0000000ull}, {0xFF800000, 0xFFF0000000000000ull},
    {0xFF800001, 0xFFF0000020000000ull}, {0xFFBFFFFF, 0xFFF7FFFFE0000000ull},
    {0xFFC00000, 0xFFF8000000000000ull}, {0xFFFFFFFF, 0xFFFFFFFFE0000000ull},
};

/** Results of stfs on the console. */
constexpr Store kStores[] = {
    {0x0000000000000000ull, 0x00000000}, {0x0000000000000001ull, 0x00000000},
    {0x3680000000000001ull, 0x00000000}, {0x3690000000000000ull, 0x00000000},
    {0x36A0000000000000ull, 0x00000001}, {0x36A8000000000000ull, 0x00000001},
    {0x3800000000000000ull, 0x00400000}, {0x380FFFFFFFFFFFFFull, 0x007FFFFF},
    {0x3810000000000000ull, 0x00800000}, {0x3FF0000000000000ull, 0x3F800000},
    {0x3FF0000010000000ull, 0x3F800000}, {0x3FF0000030000000ull, 0x3F800001},
    {0x400921FB54442D18ull, 0x40490FDA}, {0x47EFFFFFE0000000ull, 0x7F7FFFFF},
    {0x47EFFFFFFFFFFFFFull, 0x7F7FFFFF}, {0x47F0000000000000ull, 0x7F800000},
    {0x7E37E43C8800759Cull, 0x71BF21E4}, {0x7FEFFFFFFFFFFFFFull, 0x7F7FFFFF},
    {0x7FF0000000000000ull, 0x7F800000}, {0x7FF0000000000001ull, 0x7F800000},
    {0x7FF4000000000000ull, 0x7FA00000}, {0x7FF8000000000000ull, 0x7FC00000},
    {0x7FF8000000000001ull, 0x7FC00000}, {0x7FF8000020000000ull, 0x7FC00001},
    {0x8000000000000000ull, 0x80000000}, {0x800FFFFFFFFFFFFFull, 0x80000000},
    {0xB7F5555555555555ull, 0x802AAAAA}, {0xBFF000001FFFFFFFull, 0xBF800000},
    {0xC004000000000000ull, 0xC0200000}, {0xC00921FB54442D18ull, 0xC0490FDA},
    {0xC7F0000000000001ull, 0xFF800000}, {0xFE37E43C8800759Cull, 0xF1BF21E4},
    {0xFFF0000000000000ull, 0xFF800000}, {0xFFF0000020000000ull, 0xFF800001},
    {0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFF},
};

}  // namespace

REX_TEST_CASE("SingleToDouble matches lfs on the console", "[ppc][fpu]") {
  for (const auto& [single, loaded] : kLoads) {
    CAPTURE(single);
    CHECK(rex::ppc::SingleToDouble(single) == loaded);
  }
}

REX_TEST_CASE("DoubleToSingle matches stfs on the console", "[ppc][fpu]") {
  for (const auto& [value, stored] : kStores) {
    CAPTURE(value);
    CHECK(rex::ppc::DoubleToSingle(value) == stored);
  }
}
