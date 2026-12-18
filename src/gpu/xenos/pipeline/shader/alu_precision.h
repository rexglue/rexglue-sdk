/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - The toward zero sums and products of the shader ALU
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

#include <rex/types.h>

namespace rex::gpu::alu {

/** The NaN of infinity minus infinity, and of a dot product with a NaN in it. */
inline constexpr u32 kGeneratedNaN = UINT32_C(0xFFC00000);

namespace sum_detail {

constexpr bool IsNaN(u32 bits) {
  return (bits & 0x7FFFFFFF) > 0x7F800000;
}
constexpr bool IsInfinity(u32 bits) {
  return (bits & 0x7FFFFFFF) == 0x7F800000;
}
/** Denormals are zeros of their sign. */
constexpr bool IsZero(u32 bits) {
  return !(bits & 0x7F800000);
}

/** mantissa * 2^(exponent - 150), negated if negative. The mantissa is 0 or has 24 bits. */
struct Term {
  bool negative = false;
  u32 mantissa = 0;
  i32 exponent = 0;
};

constexpr Term GetTerm(u32 bits) {
  if (IsZero(bits)) {
    return {(bits >> 31) != 0};
  }
  return {(bits >> 31) != 0, (bits & 0x7FFFFF) | 0x800000, static_cast<i32>((bits >> 23) & 0xFF)};
}

/** The product cut to 24 bits, with no limit on its exponent. A zero product is +0. */
constexpr Term GetProduct(u32 a, u32 b) {
  if (IsZero(a) || IsZero(b)) {
    return {};
  }
  const Term a_term = GetTerm(a), b_term = GetTerm(b);
  const u64 product = static_cast<u64>(a_term.mantissa) * b_term.mantissa;
  const u32 shift = (product >> 47) ? 24 : 23;
  return {a_term.negative != b_term.negative, static_cast<u32>(product >> shift),
          a_term.exponent + b_term.exponent - 150 + static_cast<i32>(shift)};
}

/** magnitude * 2^(exponent - 150) cut to 24 bits. Overflow saturates and denormals are flushed. */
constexpr u32 Pack(bool negative, u64 magnitude, i32 exponent) {
  const u32 sign = static_cast<u32>(negative) << 31;
  if (!magnitude) {
    return sign;
  }
  const i32 excess_bits = static_cast<i32>(std::bit_width(magnitude)) - 24;
  const u64 mantissa = excess_bits > 0 ? magnitude >> excess_bits : magnitude << -excess_bits;
  exponent += excess_bits;
  if (exponent >= 255) {
    return sign | 0x7F7FFFFF;
  }
  if (exponent <= 0) {
    return sign;
  }
  return sign | (static_cast<u32>(exponent) << 23) | (static_cast<u32>(mantissa) & 0x7FFFFF);
}

/** a + b of finite terms, exact until it is packed. */
constexpr u32 AddTerms(const Term& a, const Term& b) {
  if (!a.mantissa && !b.mantissa) {
    return Pack(a.negative && b.negative, 0, 0);
  }
  if (!a.mantissa || !b.mantissa) {
    const Term& term = a.mantissa ? a : b;
    return Pack(term.negative, term.mantissa, term.exponent);
  }
  const Term& larger = a.exponent >= b.exponent ? a : b;
  const Term& smaller = a.exponent >= b.exponent ? b : a;
  // Below two bits under the larger term, only whether anything is left matters.
  const u32 shift = static_cast<u32>(std::min(larger.exponent - smaller.exponent, 31));
  const i64 large_mantissa = static_cast<i64>(larger.mantissa) << 31;
  const i64 small_mantissa = static_cast<i64>(smaller.mantissa) << (31 - shift);
  const i64 sum =
      large_mantissa + (larger.negative == smaller.negative ? small_mantissa : -small_mantissa);
  if (!sum) {
    return 0;
  }
  return Pack(larger.negative != (sum < 0), static_cast<u64>(sum < 0 ? -sum : sum),
              larger.exponent - 31);
}

constexpr u32 AddSpecial(u32 a, u32 b) {
  if (IsNaN(a)) {
    return a;
  }
  if (IsNaN(b)) {
    return b;
  }
  if (IsInfinity(a)) {
    return IsInfinity(b) && a != b ? kGeneratedNaN : a;
  }
  return b;
}

/** Whether the product is an infinity or a NaN: a zero factor wins over both. */
constexpr bool IsProductSpecial(u32 a, u32 b) {
  return !IsZero(a) && !IsZero(b) && (IsNaN(a) || IsNaN(b) || IsInfinity(a) || IsInfinity(b));
}

constexpr u32 GetSpecialProduct(u32 a, u32 b) {
  return IsNaN(a) ? a : IsNaN(b) ? b : UINT32_C(0x7F800000) | ((a ^ b) & UINT32_C(0x80000000));
}

}  // namespace sum_detail

/** a + b cut toward zero, as the shader ALU sums. */
constexpr u32 AddBits(u32 a, u32 b) {
  using namespace sum_detail;
  if (IsNaN(a) || IsNaN(b) || IsInfinity(a) || IsInfinity(b)) {
    return AddSpecial(a, b);
  }
  return AddTerms(GetTerm(a), GetTerm(b));
}

/** a * b cut toward zero, as the shader ALU multiplies. 0 times anything is +0. */
constexpr u32 MultiplyBits(u32 a, u32 b) {
  using namespace sum_detail;
  if (IsProductSpecial(a, b)) {
    return GetSpecialProduct(a, b);
  }
  const Term product = GetProduct(a, b);
  return Pack(product.negative, product.mantissa, product.exponent);
}

/**
 * a * b + c as the shader ALU does it: the product is cut to 24 bits but can't overflow or
 * underflow, and the sum is cut again.
 */
constexpr u32 MultiplyAddBits(u32 a, u32 b, u32 c) {
  using namespace sum_detail;
  if (IsProductSpecial(a, b)) {
    return AddSpecial(GetSpecialProduct(a, b), c);
  }
  if (IsNaN(c) || IsInfinity(c)) {
    return c;
  }
  return AddTerms(GetProduct(a, b), GetTerm(c));
}

/**
 * a . b as the shader ALU sums it, plus addend for DP2ADD, +0 otherwise. The terms are added from
 * the last one to the first one, each sum rounded down to one bit below the 24 bits of the largest
 * term so far. The sum is not normalized when terms cancel.
 */
constexpr u32 DotBits(std::span<const u32> a, std::span<const u32> b, u32 addend = 0) {
  using namespace sum_detail;
  std::array<Term, 5> terms;
  u32 special = 0;
  auto add_special = [&](u32 bits) {
    bits = IsNaN(bits) ? kGeneratedNaN : bits;
    special = special && special != bits ? kGeneratedNaN : bits;
  };
  for (size_t i = 0; i < a.size(); ++i) {
    if (IsProductSpecial(a[i], b[i])) {
      add_special(GetSpecialProduct(a[i], b[i]));
    } else {
      terms[i] = GetProduct(a[i], b[i]);
    }
  }
  if (IsNaN(addend) || IsInfinity(addend)) {
    add_special(addend);
  } else {
    terms[a.size()] = GetTerm(addend);
  }
  if (special) {
    return special;
  }
  // In halves of the last mantissa bit at the exponent.
  i64 sum = 0;
  i32 exponent = INT16_MIN;
  for (size_t i = a.size() + 1; i-- > 0;) {
    if ((sum < 0 ? -sum : sum) >> 25) {
      sum >>= 1;
      ++exponent;
    }
    const Term& term = terms[i];
    if (!term.mantissa) {
      continue;
    }
    const i64 value = static_cast<i64>(term.mantissa) * (term.negative ? -2 : 2);
    const i32 larger_exponent = std::max(exponent, term.exponent);
    sum = (sum >> std::min(larger_exponent - exponent, 31)) +
          (value >> std::min(larger_exponent - term.exponent, 31));
    exponent = larger_exponent;
  }
  return Pack(sum < 0, static_cast<u64>(sum < 0 ? -sum : sum), exponent - 1);
}

}  // namespace rex::gpu::alu
