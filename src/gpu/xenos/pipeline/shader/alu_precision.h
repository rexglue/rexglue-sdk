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
 * @modified    Rien Gupta, 2026 - Moved the console scalar estimates and toward zero sums and
 *              products of the shader ALU out of the shader interpreter
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

#include <rex/types.h>

namespace rex::gpu::alu {

/**
 * Process wide shader ALU precision choices, from the gpu.xenos settings. All off keeps the host
 * results (RCP, RSQ, SQRT, EXP and LOG rounded to 21 mantissa bits, sums and products rounded to
 * nearest).
 */
struct Precision {
  /** RCP, RSQ, SQRT, EXP, LOG, SIN and COS give the console's estimate. */
  bool exact_scalar_estimates = false;
  /**
   * Sums and products are the console's, see AddBits, MultiplyBits, MultiplyAddBits, DotBits, and
   * so are denormals in comparisons, and NaNs in sign changes, rounding and the saturate modifier.
   */
  bool round_toward_zero = false;
  /**
   * The two above apply to every vertex shader result instead of only the results that may reach a
   * vertex fetch index, the address register, a memory export, a floor, trunc or frc operand, or
   * the position's Z or W.
   */
  bool all_vertex_results = false;
  /** They also apply to every pixel shader result. */
  bool pixel_shaders = false;

  bool operator==(const Precision&) const = default;
};

/**
 * The RCP, RSQ, SQRT, EXP and LOG of the shader ALU each evaluate a cubic in the low bits of the
 * mantissa, or of the fraction for EXP, with the integer coefficients of one of 32 segments. SIN
 * and COS do it in the low bits of an angle within [0, pi / 4], which takes 26 segments.
 */
struct ScalarEstimate {
  /** Offset bits below a sticky bit that the square leaves out. */
  u32 square_input_shift;
  u32 square_shift;
  /** How much coarser the square in the cubic term is. */
  u32 square_coarse_shift;
  /** Offset bits below the block that sets the cubic coefficient. */
  u32 block_shift;
  u32 cubic_shift;
  bool cubic_rounds_up;
  /**
   * C0 and the magnitudes of C1, C2 and C3 of each segment. RSQ and SQRT use segments 16 to 31 for
   * operands with an odd exponent.
   */
  u32 coefficients[32][4];
};

enum class ScalarEstimateOp : u8 {
  kRcp,
  kRsq,
  kSqrt,
  kExp,
  kLog,
  kSin,
  kCos,
};
inline constexpr u32 kScalarEstimateOpCount = 7;

// Fitted to every mantissa of each function on two binades on the console.
inline constexpr ScalarEstimate kRcpEstimate = {
    4,
    14,
    4,
    9,
    9,
    true,
    {
        {33554433, 1048569, 32731, 962}, {32537632, 985983, 29846, 852},
        {31580642, 928836, 27292, 758},  {30678338, 876519, 25019, 676},
        {29826162, 828500, 22993, 605},  {29020050, 784321, 21180, 543},
        {28256364, 743585, 19552, 488},  {27531842, 705941, 18088, 441},
        {26843546, 671085, 16765, 399},  {26188825, 638748, 15569, 362},
        {25565282, 608695, 14483, 329},  {24970741, 580713, 13496, 299},
        {24403224, 554617, 12597, 273},  {23860930, 530241, 11776, 250},
        {23342214, 507438, 11025, 229},  {22845571, 486073, 10336, 210},
        {22369622, 466032, 9704, 194},   {21913099, 447205, 9122, 178},
        {21474837, 429495, 8585, 165},   {21053762, 412818, 8090, 152},
        {20648882, 397092, 7633, 141},   {20259280, 382249, 7210, 131},
        {19884108, 368223, 6816, 121},   {19522579, 354955, 6451, 113},
        {19173962, 342390, 6111, 105},   {18837576, 330482, 5796, 98},
        {18512791, 319185, 5501, 91},    {18199014, 308457, 5226, 85},
        {17895698, 298261, 4969, 80},    {17602325, 288561, 4730, 75},
        {17318417, 279328, 4504, 70},    {17043522, 270530, 4292, 66},
    },
};
inline constexpr ScalarEstimate kRsqEstimate = {
    4,
    15,
    3,
    8,
    11,
    true,
    {
        {33554433, 1048548, 48997, 2300}, {32552581, 957406, 42120, 1872},
        {31635422, 878744, 36523, 1541},  {30791659, 810293, 31913, 1281},
        {30011997, 750289, 28078, 1075},  {29288710, 697341, 24858, 910},
        {28615316, 650341, 22133, 776},   {27986331, 608392, 19807, 666},
        {27397080, 570767, 17810, 576},   {26843546, 536866, 16085, 501},
        {26322263, 506194, 14583, 437},   {25830214, 478333, 13272, 384},
        {25364767, 452938, 12119, 339},   {24923607, 429714, 11102, 300},
        {24504693, 408409, 10200, 267},   {24106216, 388807, 9399, 239},
        {23726567, 741435, 34646, 1626},  {23018151, 676989, 29784, 1323},
        {22369622, 621366, 25825, 1089},  {21772991, 572963, 22566, 906},
        {21221687, 530534, 19854, 760},   {20710246, 493095, 17577, 643},
        {20234084, 459859, 15651, 549},   {19789325, 430197, 14006, 471},
        {19372661, 403593, 12594, 407},   {18981254, 379622, 11373, 354},
        {18612651, 357933, 10312, 309},   {18264720, 338233, 9384, 272},
        {17935599, 320275, 8569, 240},    {17623652, 303854, 7850, 212},
        {17327435, 288788, 7212, 189},    {17045669, 274928, 6646, 169},
    },
};
inline constexpr ScalarEstimate kSqrtEstimate = {
    5,
    14,
    4,
    10,
    9,
    false,
    {
        {33554432, 524286, 16360, 475}, {34587116, 508633, 14940, 410},
        {35589849, 494303, 13714, 357}, {36565094, 481119, 12647, 313},
        {37514995, 468936, 11712, 275}, {38441431, 457636, 10886, 245},
        {39346059, 447114, 10153, 219}, {40230350, 437286, 9498, 196},
        {41095618, 428079, 8911, 177},  {41943040, 419430, 8382, 160},
        {42773675, 411285, 7904, 146},  {43588485, 403597, 7469, 133},
        {44388341, 396325, 7072, 121},  {45174036, 389432, 6710, 111},
        {45946298, 382886, 6377, 103},  {46705792, 376660, 6071, 95},
        {47453132, 741453, 23137, 671}, {48913569, 719315, 21129, 579},
        {50331648, 699049, 19395, 504}, {51710852, 680405, 17886, 442},
        {53054215, 663177, 16563, 390}, {54364393, 647195, 15395, 346},
        {55643730, 632315, 14359, 309}, {56894307, 618416, 13433, 278},
        {58117981, 605395, 12603, 250}, {59316416, 593164, 11855, 226},
        {60491112, 581645, 11178, 206}, {61643427, 570773, 10563, 187},
        {62774594, 560487, 10004, 171}, {63885735, 550739, 9490, 157},
        {64977878, 541482, 9020, 145},  {66051965, 532677, 8587, 134},
    },
};
inline constexpr ScalarEstimate kExpEstimate = {
    5,
    13,
    6,
    12,
    6,
    false,
    {
        {33554432, 363410, 7872, 58},   {34289178, 371367, 8045, 60},
        {35040013, 379499, 8221, 61},   {35807290, 387809, 8401, 62},
        {36591367, 396301, 8585, 64},   {37392614, 404979, 8773, 65},
        {38211405, 413847, 8965, 66},   {39048126, 422909, 9161, 68},
        {39903169, 432169, 9362, 69},   {40776934, 441633, 9567, 71},
        {41669833, 451303, 9776, 72},   {42582284, 461185, 9990, 74},
        {43514714, 471284, 10209, 76},  {44467562, 481604, 10432, 77},
        {45441275, 492149, 10661, 79},  {46436310, 502926, 10894, 81},
        {47453132, 513939, 11133, 82},  {48492221, 525192, 11377, 84},
        {49554062, 536693, 11626, 85},  {50639155, 548445, 11880, 87},
        {51748008, 560454, 12140, 90},  {52881142, 572726, 12406, 92},
        {54039088, 585267, 12678, 94},  {55222390, 598083, 12955, 96},
        {56431603, 611179, 13239, 98},  {57667294, 624562, 13529, 100},
        {58930043, 638238, 13825, 102}, {60220443, 652214, 14128, 104},
        {61539099, 666496, 14437, 106}, {62886630, 681090, 14753, 109},
        {64263668, 696004, 15076, 111}, {65670859, 711244, 15406, 113},
    },
};
inline constexpr ScalarEstimate kLogEstimate = {
    4,
    14,
    5,
    10,
    8,
    false,
    {
        {0, 756386, 23623, 470},        {1489619, 733466, 22213, 430},
        {2934765, 711894, 20926, 394},  {4338018, 691554, 19748, 361},
        {5701736, 672344, 18666, 332},  {7028088, 654173, 17671, 307},
        {8319066, 636958, 16754, 283},  {9576509, 620626, 15906, 262},
        {10802114, 605110, 15121, 243}, {11997454, 590351, 14392, 226},
        {13163988, 576295, 13715, 211}, {14303071, 562893, 13085, 197},
        {15415967, 550100, 12497, 184}, {16503851, 537876, 11948, 172},
        {17567824, 526183, 11434, 161}, {18608913, 514988, 10953, 151},
        {19628084, 504259, 10501, 142}, {20626239, 493967, 10078, 133},
        {21604228, 484088, 9678, 126},  {22562850, 474596, 9303, 118},
        {23502856, 465469, 8949, 111},  {24424957, 456686, 8614, 105},
        {25329821, 448230, 8297, 100},  {26218081, 440080, 7998, 95},
        {27090335, 432222, 7715, 90},   {27947151, 424639, 7447, 85},
        {28789064, 417318, 7192, 81},   {29616586, 410245, 6951, 77},
        {30430198, 403407, 6721, 73},   {31230362, 396794, 6502, 70},
        {32017515, 390393, 6295, 66},   {32792072, 384197, 6096, 64},
    },
};

// Fitted to 345,000 angles on the console.
inline constexpr ScalarEstimate kSinEstimate = {
    5,
    14,
    6,
    12,
    7,
    true,
    {
        {0, 1048574, 0, 172},           {1048405, 1048064, 512, 170},
        {2095786, 1046529, 1023, 170},  {3141122, 1043971, 1534, 170},
        {4183389, 1040394, 2044, 169},  {5221572, 1035802, 2550, 168},
        {6254656, 1030197, 3055, 167},  {7281633, 1023588, 3556, 166},
        {8301499, 1015977, 4055, 166},  {9313259, 1007377, 4548, 163},
        {10315924, 997790, 5039, 163},  {11308516, 987232, 5522, 160},
        {12290066, 975708, 6002, 158},  {13259615, 963232, 6475, 156},
        {14216216, 949815, 6942, 153},  {15158935, 935470, 7403, 151},
        {16086851, 920212, 7856, 148},  {16999059, 904056, 8301, 146},
        {17894668, 887015, 8740, 144},  {18772803, 869111, 9167, 140},
        {19632606, 850357, 9587, 137},  {20473239, 830772, 9998, 134},
        {21293880, 810376, 10398, 130}, {22093727, 789188, 10790, 128},
        {22872001, 767232, 11169, 123}, {23627940, 744525, 11538, 119},
    },
};
inline constexpr ScalarEstimate kCosEstimate = {
    5,
    14,
    6,
    12,
    7,
    false,
    {
        {33554431, 0, 16387, 2},        {33538049, 32763, 16378, 8},
        {33488917, 65493, 16354, 13},   {33407083, 98161, 16315, 18},
        {33292629, 130731, 16258, 24},  {33145664, 163174, 16186, 29},
        {32966333, 195459, 16099, 34},  {32754812, 227551, 15995, 40},
        {32511305, 259423, 15877, 45},  {32236052, 291040, 15743, 50},
        {31929322, 322372, 15592, 55},  {31591412, 353392, 15428, 60},
        {31222654, 384065, 15248, 65},  {30823408, 414364, 15053, 70},
        {30394063, 444256, 14842, 75},  {29935039, 473717, 14618, 79},
        {29446784, 502715, 14381, 84},  {28929774, 531220, 14127, 89},
        {28384516, 559208, 13861, 93},  {27811540, 586650, 13581, 98},
        {27211406, 613520, 13289, 102}, {26584702, 639788, 12982, 106},
        {25932037, 665435, 12664, 110}, {25254051, 690430, 12332, 114},
        {24551404, 714751, 11990, 118}, {23824783, 738374, 11633, 122},
    },
};

/** Angles of SIN and COS in fixed point with 24 fraction bits. */
inline constexpr u32 kEstimateHalfPi = 26353589;
inline constexpr u32 kEstimatePi = kEstimateHalfPi * 2;
inline constexpr u32 kEstimateQuarterPi = kEstimateHalfPi / 2;

constexpr const ScalarEstimate& GetScalarEstimate(ScalarEstimateOp op) {
  switch (op) {
    case ScalarEstimateOp::kRcp:
      return kRcpEstimate;
    case ScalarEstimateOp::kRsq:
      return kRsqEstimate;
    case ScalarEstimateOp::kSqrt:
      return kSqrtEstimate;
    case ScalarEstimateOp::kExp:
      return kExpEstimate;
    case ScalarEstimateOp::kSin:
      return kSinEstimate;
    case ScalarEstimateOp::kCos:
      return kCosEstimate;
    case ScalarEstimateOp::kLog:
      break;
  }
  return kLogEstimate;
}

namespace detail {

/** Drops a bit, ORing it into the new lowest bit. */
constexpr u32 RoundToOdd1(u32 value) {
  return (value >> 1) | (value & 1);
}

/** Shifts right, appending a bit set if any bit shifted out was. */
constexpr u32 ShiftRightSticky(u32 value, u32 shift) {
  return ((value >> shift) << 1) | static_cast<u32>((value & ((u32{1} << shift) - 1)) != 0);
}

/**
 * The square, its coarser copy and the cubic coefficient for an offset within a segment. Every
 * intermediate here and in the functions below fits in 32 bits, the same steps the shader
 * translators emit.
 */
struct EstimateTerms {
  u32 square;
  u32 square_coarse;
  u32 cubic;
};
constexpr EstimateTerms GetEstimateTerms(const ScalarEstimate& estimate, const u32* coefficients,
                                         u32 offset) {
  EstimateTerms terms{};
  const u32 square_input = ShiftRightSticky(offset, estimate.square_input_shift);
  terms.square = RoundToOdd1((square_input * square_input) >> estimate.square_shift);
  terms.square_coarse = RoundToOdd1(terms.square >> estimate.square_coarse_shift)
                        << (estimate.square_coarse_shift + 1);
  u32 cubic = coefficients[3] * ShiftRightSticky(offset, estimate.block_shift);
  if (estimate.cubic_rounds_up) {
    cubic += (u32{1} << estimate.cubic_shift) - 1;
  }
  terms.cubic = RoundToOdd1(cubic >> estimate.cubic_shift);
  return terms;
}

/** A float from a magnitude with 25 fraction bits, the low bits truncated, or +0. */
constexpr u32 PackFixed25(u32 magnitude, u32 sign) {
  if (!magnitude) {
    return 0;
  }
  const u32 msb = 31 - static_cast<u32>(std::countl_zero(magnitude));
  const u32 significand = msb >= 23 ? magnitude >> (msb - 23) : magnitude << (23 - msb);
  return sign | ((msb + 102) << 23) | (significand & 0x7FFFFF);
}

/** The 24-bit mantissa of RCP or RSQ in [2^23, 2^24] for a result in [0.5, 1]. */
constexpr u32 ReciprocalMantissa(const ScalarEstimate& estimate, u32 offset_bits, u32 segment,
                                 u32 offset) {
  const u32* coefficients = estimate.coefficients[segment];
  const EstimateTerms terms = GetEstimateTerms(estimate, coefficients, offset);
  const u32 higher_order =
      coefficients[0] +
      ((coefficients[2] * terms.square - terms.cubic * terms.square_coarse) >> (offset_bits - 3));
  // floor(C1 * offset / 2^offset_bits), the offset split to stay in 32 bits.
  const u32 linear =
      (coefficients[1] * (offset >> 12) + ((coefficients[1] * (offset & 0xFFF)) >> 12)) >>
      (offset_bits - 12);
  // The linear term is subtracted in ones' complement.
  return (higher_order - (linear + 1)) >> 1;
}

/** The mantissa of 2^(fraction / 2^23) for a result in [1, 2). */
constexpr u32 ExpMantissa(u32 fraction) {
  const u32* coefficients = kExpEstimate.coefficients[fraction >> 18];
  const u32 offset = fraction & 0x3FFFF;
  const EstimateTerms terms = GetEstimateTerms(kExpEstimate, coefficients, offset);
  const u32 higher_order =
      coefficients[0] +
      ((coefficients[2] * terms.square + terms.cubic * terms.square_coarse) >> 14);
  // floor((C1 * offset + higher_order * 2^17) / 2^19) in 32 bits.
  const u32 linear_low = coefficients[1] * (offset & 0x1FF) + ((higher_order & 3) << 17);
  const u32 linear_high = coefficients[1] * (offset >> 9) + (linear_low >> 9);
  return ((higher_order >> 2) + (linear_high >> 10)) & 0x7FFFFF;
}

}  // namespace detail

/** The shader ALU RCP as the console computes it, bit for bit. */
constexpr f32 Rcp(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 sign = bits & UINT32_C(0x80000000);
  const u32 exponent = (bits >> 23) & 0xFF;
  u32 result;
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    result = bits;
  } else if (!exponent) {
    // Denormals are zero.
    result = sign | UINT32_C(0x7F800000);
  } else if (exponent == 0xFF) {
    result = sign;
  } else {
    const i32 magnitude = (INT32_C(252) - static_cast<i32>(exponent)) * (INT32_C(1) << 23) +
                          static_cast<i32>(detail::ReciprocalMantissa(
                              kRcpEstimate, 18, (bits >> 18) & 0x1F, bits & 0x3FFFF));
    // Results up to the smallest normal value are +0 whatever the sign.
    result = magnitude > (INT32_C(1) << 23) ? sign | static_cast<u32>(magnitude) : 0;
  }
  return std::bit_cast<f32>(result);
}

/** The shader ALU RSQ as the console computes it, bit for bit. */
constexpr f32 Rsq(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 sign = bits & UINT32_C(0x80000000);
  const u32 exponent = (bits >> 23) & 0xFF;
  u32 result;
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    result = bits;
  } else if (!exponent) {
    // Denormals are zero.
    result = sign | UINT32_C(0x7F800000);
  } else if (sign) {
    result = UINT32_C(0xFFC00000);
  } else if (exponent == 0xFF) {
    result = 0;
  } else {
    // Segments 16 to 31 are for an odd unbiased exponent, an even biased one.
    result =
        ((189 - ((exponent + 1) >> 1)) << 23) +
        detail::ReciprocalMantissa(kRsqEstimate, 19, ((bits >> 19) & 0x1F) ^ 0x10, bits & 0x7FFFF);
  }
  return std::bit_cast<f32>(result);
}

/** The shader ALU SQRT as the console computes it, bit for bit. */
constexpr f32 Sqrt(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 exponent = (bits >> 23) & 0xFF;
  u32 result;
  // NOLINTNEXTLINE(bugprone-branch-clone): the order of the checks matters
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    result = bits;
  } else if (!exponent) {
    // Denormals are zero.
    result = bits & UINT32_C(0x80000000);
  } else if (bits & UINT32_C(0x80000000)) {
    result = UINT32_C(0xFFC00000);
  } else if (exponent == 0xFF) {
    result = bits;
  } else {
    // Segments 16 to 31 are for an odd unbiased exponent, an even biased one.
    const u32* coefficients = kSqrtEstimate.coefficients[((bits >> 19) & 0x1F) ^ 0x10];
    const u32 offset = bits & 0x7FFFF;
    const detail::EstimateTerms terms =
        detail::GetEstimateTerms(kSqrtEstimate, coefficients, offset);
    const u32 higher_order =
        coefficients[0] -
        ((coefficients[2] * terms.square - terms.cubic * terms.square_coarse + 0x7FFF) >> 15);
    const u32 linear =
        (coefficients[1] * (offset >> 12) + ((coefficients[1] * (offset & 0xFFF)) >> 12)) >> 6;
    // The mantissa of a result in [1, 2).
    result = (((exponent + 127) >> 1) << 23) | (((linear + higher_order) >> 2) & 0x7FFFFF);
  }
  return std::bit_cast<f32>(result);
}

/** The shader ALU EXP (2^x) as the console computes it, bit for bit. */
constexpr f32 Exp(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const bool negative = (bits & UINT32_C(0x80000000)) != 0;
  const u32 exponent = (bits >> 23) & 0xFF;
  u32 result;
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    result = bits;
  } else if (!exponent) {
    // Denormals are zero.
    result = UINT32_C(0x3F800000);
  } else if (exponent >= 127 + 7) {
    result = negative ? 0 : UINT32_C(0x7F800000);
  } else {
    // |x| truncated to fixed point with 23 fraction bits.
    const u32 significand = (bits & 0x7FFFFF) | 0x800000;
    const u32 fixed = exponent >= 127       ? significand << (exponent - 127)
                      : 127 - exponent < 24 ? significand >> (127 - exponent)
                                            : 0;
    const u32 integer = fixed >> 23;
    const u32 fraction = fixed & 0x7FFFFF;
    if (!negative) {
      result = ((127 + integer) << 23) | detail::ExpMantissa(fraction);
    } else if (!fraction) {
      result = integer < 127 ? (127 - integer) << 23 : 0;
    } else if (integer >= 126) {
      // Results below the normal range are +0.
      result = 0;
    } else {
      // 2^-(i + f) = 2^-(i + 1) * 2^(1 - f), with 1 - f in ones' complement.
      result = ((126 - integer) << 23) | detail::ExpMantissa(0x7FFFFF - fraction);
    }
  }
  return std::bit_cast<f32>(result);
}

/** The shader ALU LOG (log2) as the console computes it, bit for bit. */
constexpr f32 Log(f32 value) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 exponent = (bits >> 23) & 0xFF;
  u32 result;
  // NOLINTNEXTLINE(bugprone-branch-clone): the order of the checks matters
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    result = bits;
  } else if (!exponent) {
    // Denormals are zero, and the sign of a zero doesn't matter.
    result = UINT32_C(0xFF800000);
  } else if (bits & UINT32_C(0x80000000)) {
    result = UINT32_C(0xFFC00000);
  } else if (exponent == 0xFF) {
    result = bits;
  } else {
    const u32* coefficients = kLogEstimate.coefficients[(bits >> 18) & 0x1F];
    const u32 offset = bits & 0x3FFFF;
    const detail::EstimateTerms terms =
        detail::GetEstimateTerms(kLogEstimate, coefficients, offset);
    const u32 linear =
        (coefficients[1] * (offset >> 9) + ((coefficients[1] * (offset & 0x1FF)) >> 9)) >> 8;
    // log2 of the mantissa with 25 fraction bits.
    const u32 mantissa_log =
        coefficients[0] + linear -
        ((coefficients[2] * terms.square - terms.cubic * terms.square_coarse + 0x7FFF) >> 15);
    // The exponent added, negative sums negated in ones' complement.
    u32 magnitude;
    u32 sign;
    if (exponent >= 127) {
      magnitude = ((exponent - 127) << 25) | mantissa_log;
      sign = 0;
    } else {
      magnitude = ((126 - exponent) << 25) | (mantissa_log ^ 0x1FFFFFF);
      sign = UINT32_C(0x80000000);
    }
    result = detail::PackFixed25(magnitude, sign);
  }
  return std::bit_cast<f32>(result);
}

namespace detail {

constexpr f32 SinOrCos(f32 value, bool is_cos) {
  const u32 bits = std::bit_cast<u32>(value);
  const u32 exponent = (bits >> 23) & 0xFF;
  if ((bits & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) {
    return value;
  }
  if (exponent == 0xFF) {
    return std::bit_cast<f32>(UINT32_C(0xFFC00000));
  }
  u32 sign = is_cos ? 0 : bits & UINT32_C(0x80000000);
  if (!exponent) {
    // Denormals are zero.
    return is_cos ? 1.0f : std::bit_cast<f32>(sign);
  }
  // The magnitude truncated to fixed point. Angles beyond pi are pi.
  const u32 significand = (bits & 0x7FFFFF) | 0x800000;
  const u32 angle = std::min(exponent < 126 ? significand >> std::min(126 - exponent, UINT32_C(24))
                                            : significand << std::min(exponent - 126, UINT32_C(3)),
                             kEstimatePi);
  if (!angle) {
    return std::bit_cast<f32>(is_cos ? UINT32_C(0x3F7FFFFF) : sign | UINT32_C(0x33800000));
  }
  const bool is_obtuse = angle > kEstimateHalfPi;
  const u32 acute = is_obtuse ? kEstimatePi - angle : angle;
  if (is_cos && is_obtuse) {
    sign = UINT32_C(0x80000000);
  }
  // sin(x) = cos(pi / 2 - x) and the other way around.
  const bool is_complement = acute > kEstimateQuarterPi;
  const u32 reduced = is_complement ? kEstimateHalfPi - acute : acute;
  const bool use_cos = is_cos != is_complement;
  const ScalarEstimate& estimate = use_cos ? kCosEstimate : kSinEstimate;
  const u32* coefficients = estimate.coefficients[reduced >> 19];
  const u32 offset = reduced & 0x7FFFF;
  const EstimateTerms terms = GetEstimateTerms(estimate, coefficients, offset);
  const u32 linear =
      (coefficients[1] * (offset >> 12) + ((coefficients[1] * (offset & 0xFFF)) >> 12)) >> 7;
  const u32 quadratic = coefficients[2] * terms.square;
  const u32 cubic = terms.cubic * terms.square_coarse;
  // The result with 25 fraction bits.
  u32 magnitude = use_cos ? coefficients[0] - linear - ((quadratic - cubic + 0x7FFF) >> 15)
                          : coefficients[0] + linear - ((quadratic + cubic + 0x7FFF) >> 15);
  // COS is exact at the ends of the quadrants.
  magnitude += use_cos && !reduced;
  return std::bit_cast<f32>(PackFixed25(magnitude, magnitude ? sign : 0));
}

}  // namespace detail

/** The shader ALU SIN as the console computes it, bit for bit. */
constexpr f32 Sin(f32 value) {
  return detail::SinOrCos(value, false);
}

/** The shader ALU COS as the console computes it, bit for bit. */
constexpr f32 Cos(f32 value) {
  return detail::SinOrCos(value, true);
}

constexpr f32 ScalarEstimateResult(ScalarEstimateOp op, f32 value) {
  switch (op) {
    case ScalarEstimateOp::kRcp:
      return Rcp(value);
    case ScalarEstimateOp::kRsq:
      return Rsq(value);
    case ScalarEstimateOp::kSqrt:
      return Sqrt(value);
    case ScalarEstimateOp::kExp:
      return Exp(value);
    case ScalarEstimateOp::kSin:
      return Sin(value);
    case ScalarEstimateOp::kCos:
      return Cos(value);
    case ScalarEstimateOp::kLog:
      break;
  }
  return Log(value);
}

/** The NaN of infinity minus infinity, and of a dot product with a NaN in it. */
inline constexpr u32 kGeneratedNaN = UINT32_C(0xFFC00000);

/** A denormal as a zero of its sign, as comparisons, floor and trunc see it. */
constexpr u32 FlushDenormalBits(u32 bits) {
  return (bits & 0x7F800000) ? bits : bits & UINT32_C(0x80000000);
}

/** The saturate modifier: NaN and positive denormals are unchanged, and -0 becomes +0. */
constexpr u32 SaturateBits(u32 bits) {
  if ((bits & 0x7FFFFFFF) > 0x7F800000) {
    return bits;
  }
  return (bits >> 31) ? 0 : std::min(bits, UINT32_C(0x3F800000));
}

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
