#include "gpu/xd3d/format.h"

#include <algorithm>
#include <array>

#include <rex/logging/log_category.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/xenos/texture_value_rows.h"
#include "xenos/texture_lacking_components.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kSwizzleOne = 5;
constexpr u32 kSignAndNumFormatMask = 0x1FFu << kSignShift;

u32 GetSwizzleSource(u32 title_format, u32 component) {
  return (title_format >> (kSwizzleShift + component * 3)) & 7;
}

xenos::TextureSign GetSign(u32 title_format, u32 source) {
  return static_cast<xenos::TextureSign>((title_format >> (kSignShift + source * 2)) & 3);
}

/** Returns the bits of a component of a fixed point format that the value rows scale, or 0. */
u32 GetFixedBits(xenos::TextureFormat format) {
  using Format = xenos::TextureFormat;
  switch (rex::xenos::GetBaseFormat(format)) {
    case Format::k_8:
    case Format::k_8_8:
    case Format::k_8_8_8_8:
    case Format::k_DXT1:
    case Format::k_DXT2_3:
    case Format::k_DXT4_5:
    case Format::k_DXN:
    case Format::k_DXT5A:
      return 8;
    case Format::k_16:
    case Format::k_16_16:
    case Format::k_16_16_16_16:
      return 16;
    default:
      return 0;
  }
}

/** True for a format whose components the console reads as they are with any sign. */
bool HasIgnoredSigns(xenos::TextureFormat format) {
  using Format = xenos::TextureFormat;
  switch (format) {
    case Format::k_16_FLOAT:
    case Format::k_16_16_FLOAT:
    case Format::k_16_16_16_16_FLOAT:
    case Format::k_32_FLOAT:
    case Format::k_32_32_FLOAT:
    case Format::k_32_32_32_32_FLOAT:
    case Format::k_24_8_FLOAT:
      return true;
    default:
      return false;
  }
}

/** True when the host stores the title format as floats or as depth. */
bool IsFloatOrDepth(xenos::TextureFormat format) {
  bool bgra = false;
  const HostFormat stored = GetHostFormat(static_cast<u32>(format), bgra);
  return IsDepth(stored) || nri::nriGetFormatProps(GetNRIFormat(stored))->isFloat;
}

/** What the rows of one component are given from. */
struct ValueComponent {
  TextureValueKind kind = TextureValueKind::kFraction;
  f32 largest = 1.0f;
  i32 exponent = 0;
  bool is_complete = true;

  /** True when the rows return the sample. */
  bool IsIdentity() const { return kind == TextureValueKind::kFraction && exponent == 0; }
};

/** Returns the power of two that the rows of a slot multiply by. */
i32 GetRowExponent(const TextureValueSource& source) {
  return source.fetch_constant ? source.exponent : source.fetch.exp_adjust + source.exponent;
}

/** True when the fetch constant and the view select unsigned fractions with no exponent. */
bool HasHostValues(const TextureValueSource& source) {
  constexpr u32 kFetchSignMask = 0xFFu << 2;
  return (source.fetch.dword_0 & kFetchSignMask) == 0 && source.fetch.num_format == 0 &&
         (source.view_format & kSignAndNumFormatMask) == 0 && GetRowExponent(source) == 0;
}

std::array<ValueComponent, 4> GetValueComponents(const TextureValueSource& source) {
  using Kind = TextureValueKind;
  using Sign = xenos::TextureSign;
  const xenos::TextureFetch& fetch = source.fetch;
  const u32 bits = GetFixedBits(fetch.format);
  const bool is_integer = fetch.num_format != 0;
  const i32 exponent = GetRowExponent(source);
  const u8 signs = rex::xenos::GetSwizzledSigns(fetch);
  const bool has_ignored_signs = HasIgnoredSigns(fetch.format);
  const bool is_float_or_depth = !has_ignored_signs && IsFloatOrDepth(fetch.format);
  const bool view_signed = GetSampledFormat(source.view_format, source.format) != source.format;
  const bool view_linear =
      GetLinearFormat(source.view_format, source.format) != source.format ||
      (source.format == nri::Format::R8_UNORM && RequiresLinearCopy(source.view_format));
  const f32 fraction_largest = bits != 0 ? static_cast<f32>((1u << bits) - 1) : 1.0f;
  // A texture that holds the numbers gives an unsigned integer as a fraction of 1.
  const Kind integer_kind = source.holds_numbers ? Kind::kFraction : Kind::kInteger;
  const f32 integer_largest = source.holds_numbers ? 1.0f : fraction_largest;

  std::array<ValueComponent, 4> components;
  for (u32 i = 0; i < 4; ++i) {
    // A constant of the swizzle is not scaled.
    if (((fetch.swizzle >> (i * 3)) & 7) >= 4) {
      continue;
    }
    ValueComponent& component = components[i];
    component.exponent = exponent;
    const auto sign = static_cast<Sign>((signs >> (i * 2)) & 3);
    if (has_ignored_signs) {
      continue;
    }
    if (is_float_or_depth) {
      component.is_complete = sign == Sign::kUnsigned && !is_integer;
    } else if (source.fetch_constant) {
      if (sign == Sign::kUnsigned) {
        component.is_complete = !is_integer || bits != 0;
        if (is_integer && bits != 0) {
          component.kind = integer_kind;
          component.largest = integer_largest;
        }
      } else {
        component.is_complete = !is_integer && (sign != Sign::kSigned || view_signed);
      }
    } else {
      switch (sign) {
        case Sign::kUnsigned:
          component.is_complete = !view_signed && (!is_integer || bits != 0);
          if (component.is_complete && is_integer) {
            component.kind = integer_kind;
            component.largest = integer_largest;
          }
          break;
        case Sign::kUnsignedBiased:
          component.is_complete = !view_signed && bits != 0;
          if (component.is_complete) {
            component.kind = is_integer ? Kind::kBiasedInteger : Kind::kBiasedFraction;
            component.largest = is_integer ? integer_largest : fraction_largest;
          }
          break;
        case Sign::kSigned:
          component.is_complete = !is_integer && view_signed;
          break;
        case Sign::kGamma:
          component.is_complete = !is_integer && view_linear;
          break;
      }
    }
  }
  return components;
}

}  // namespace

xenos::TextureFormat GetTitleFormat(u32 format_word) {
  return static_cast<xenos::TextureFormat>(format_word & kFormatMask);
}

u32 GetLevelSize(u32 size, u32 level) {
  return std::max(size >> level, 1u);
}

u32 GetLayerCount(const HostTextureInfo& info) {
  if (info.dimension == TextureDimension::kCube) {
    return kCubeFaces;
  }
  return info.dimension == TextureDimension::k2DArray ? std::max(info.depth, 1u) : 1u;
}

u32 GetSliceCount(const HostTextureInfo& info, u32 level) {
  return info.dimension == TextureDimension::k3D ? GetLevelSize(info.depth, level)
                                                 : GetLayerCount(info);
}

bool IsBlockCompressed(HostFormat format) {
  return format == HostFormat::kBC1 || format == HostFormat::kBC2 || format == HostFormat::kBC3 ||
         format == HostFormat::kBC4 || format == HostFormat::kBC5;
}

bool HasStencil(HostFormat format) {
  return format == HostFormat::kD24S8 || format == HostFormat::kD32FS8;
}

nri::Format GetNRIFormat(HostFormat format) {
  switch (format) {
    case HostFormat::kR8:
      return nri::Format::R8_UNORM;
    case HostFormat::kRG8:
      return nri::Format::RG8_UNORM;
    case HostFormat::kRGBA8:
      return nri::Format::RGBA8_UNORM;
    case HostFormat::kBGRA8:
      return nri::Format::BGRA8_UNORM;
    case HostFormat::kRGB10A2:
      return nri::Format::R10_G10_B10_A2_UNORM;
    case HostFormat::kR16F:
      return nri::Format::R16_SFLOAT;
    case HostFormat::kRG16F:
      return nri::Format::RG16_SFLOAT;
    case HostFormat::kRGBA16F:
      return nri::Format::RGBA16_SFLOAT;
    case HostFormat::kR32F:
      return nri::Format::R32_SFLOAT;
    case HostFormat::kRG32F:
      return nri::Format::RG32_SFLOAT;
    case HostFormat::kRGBA32F:
      return nri::Format::RGBA32_SFLOAT;
    case HostFormat::kR16:
      return nri::Format::R16_UNORM;
    case HostFormat::kRG16:
      return nri::Format::RG16_UNORM;
    case HostFormat::kRGBA16:
      return nri::Format::RGBA16_UNORM;
    case HostFormat::kBC1:
      return nri::Format::BC1_RGBA_UNORM;
    case HostFormat::kBC2:
      return nri::Format::BC2_RGBA_UNORM;
    case HostFormat::kBC3:
      return nri::Format::BC3_RGBA_UNORM;
    case HostFormat::kBC4:
      return nri::Format::BC4_R_UNORM;
    case HostFormat::kBC5:
      return nri::Format::BC5_RG_UNORM;
    case HostFormat::kD24S8:
      return nri::Format::D24_UNORM_S8_UINT;
    case HostFormat::kD32F:
      return nri::Format::D32_SFLOAT;
    case HostFormat::kD32FS8:
      return nri::Format::D32_SFLOAT_S8_UINT;
    case HostFormat::kUnknown:
      break;
  }
  return nri::Format::UNKNOWN;
}

HostFormat GetHostFormat(u32 title_format, bool& bgra) {
  using Format = xenos::TextureFormat;
  // The first component of a title format is in its low bits.
  const bool reversed = ((title_format >> kSwizzleShift) & 7) != 0;
  bgra = false;
  switch (rex::xenos::GetBaseFormat(static_cast<Format>(title_format & kFormatMask))) {
    case Format::k_8:
      return HostFormat::kR8;
    case Format::k_8_8:
      return HostFormat::kRG8;
    case Format::k_8_8_8_8:
    case Format::k_1_5_5_5:
    case Format::k_5_6_5:
    case Format::k_6_5_5:
    case Format::k_4_4_4_4:
      bgra = reversed;
      return bgra ? HostFormat::kBGRA8 : HostFormat::kRGBA8;
    case Format::k_10_11_11:
    case Format::k_11_11_10:
    case Format::k_16_16_16_16:
      bgra = reversed;
      return HostFormat::kRGBA16;
    case Format::k_2_10_10_10:
      bgra = reversed;
      return HostFormat::kRGB10A2;
    case Format::k_16:
      return HostFormat::kR16;
    case Format::k_16_16:
      return HostFormat::kRG16;
    case Format::k_16_FLOAT:
    case Format::k_16_EXPAND:
      return HostFormat::kR16F;
    case Format::k_16_16_FLOAT:
    case Format::k_16_16_EXPAND:
    case Format::k_16_16_EDRAM:
      return HostFormat::kRG16F;
    case Format::k_16_16_16_16_FLOAT:
    case Format::k_16_16_16_16_EXPAND:
    case Format::k_16_16_16_16_EDRAM:
    case Format::k_2_10_10_10_FLOAT_EDRAM:
      bgra = reversed;
      return HostFormat::kRGBA16F;
    case Format::k_32_FLOAT:
      return HostFormat::kR32F;
    case Format::k_32_32_FLOAT:
      return HostFormat::kRG32F;
    case Format::k_32_32_32_32_FLOAT:
      bgra = reversed;
      return HostFormat::kRGBA32F;
    case Format::k_DXT1:
      return HostFormat::kBC1;
    case Format::k_DXT2_3:
      return HostFormat::kBC2;
    case Format::k_DXT4_5:
      return HostFormat::kBC3;
    case Format::k_DXT5A:
      return HostFormat::kBC4;
    case Format::k_DXN:
      return HostFormat::kBC5;
    case Format::k_24_8:
    case Format::k_24_8_FLOAT:
      return HostFormat::kD32FS8;
    default:
      return HostFormat::kUnknown;
  }
}

bool IsPackedFormat(u32 title_format) {
  using Format = xenos::TextureFormat;
  switch (rex::xenos::GetBaseFormat(GetTitleFormat(title_format))) {
    case Format::k_1_5_5_5:
    case Format::k_5_6_5:
    case Format::k_6_5_5:
    case Format::k_4_4_4_4:
    case Format::k_10_11_11:
    case Format::k_11_11_10:
      return true;
    default:
      return false;
  }
}

nri::Format GetSampledFormat(u32 title_format, nri::Format format) {
  if (IsPackedFormat(title_format)) {
    return format;
  }
  bool has_signed = false;
  for (u32 component = 0; component < 4; ++component) {
    const u32 source = GetSwizzleSource(title_format, component);
    if (source >= 4) {
      continue;
    }
    if (GetSign(title_format, source) != xenos::TextureSign::kSigned) {
      return format;
    }
    has_signed = true;
  }
  if (!has_signed || ((title_format >> kNumFormatShift) & 1) != 0) {
    return format;
  }
  switch (format) {
    case nri::Format::R8_UNORM:
      return nri::Format::R8_SNORM;
    case nri::Format::RG8_UNORM:
      return nri::Format::RG8_SNORM;
    case nri::Format::RGBA8_UNORM:
      return nri::Format::RGBA8_SNORM;
    case nri::Format::R16_UNORM:
      return nri::Format::R16_SNORM;
    case nri::Format::RG16_UNORM:
      return nri::Format::RG16_SNORM;
    case nri::Format::RGBA16_UNORM:
      return nri::Format::RGBA16_SNORM;
    case nri::Format::BC4_R_UNORM:
      return nri::Format::BC4_R_SNORM;
    case nri::Format::BC5_RG_UNORM:
      return nri::Format::BC5_RG_SNORM;
    default:
      return format;
  }
}

nri::Format GetLinearFormat(u32 title_format, nri::Format format) {
  bool has_gamma = false;
  for (u32 component = 0; component < 4; ++component) {
    const u32 source = GetSwizzleSource(title_format, component);
    if (source >= 4) {
      continue;
    }
    // The curve of an sRGB format does not apply to the fourth component.
    const bool is_color = source < 3;
    if (GetSign(title_format, source) !=
        (is_color ? xenos::TextureSign::kGamma : xenos::TextureSign::kUnsigned)) {
      return format;
    }
    has_gamma |= is_color;
  }
  if (!has_gamma || ((title_format >> kNumFormatShift) & 1) != 0) {
    return format;
  }
  switch (format) {
    case nri::Format::RGBA8_UNORM:
      return nri::Format::RGBA8_SRGB;
    case nri::Format::BGRA8_UNORM:
      return nri::Format::BGRA8_SRGB;
    case nri::Format::BC1_RGBA_UNORM:
      return nri::Format::BC1_RGBA_SRGB;
    case nri::Format::BC2_RGBA_UNORM:
      return nri::Format::BC2_RGBA_SRGB;
    case nri::Format::BC3_RGBA_UNORM:
      return nri::Format::BC3_RGBA_SRGB;
    default:
      return format;
  }
}

bool RequiresLinearCopy(u32 title_format) {
  if (rex::xenos::GetBaseFormat(GetTitleFormat(title_format)) != xenos::TextureFormat::k_8 ||
      ((title_format >> kNumFormatShift) & 1) != 0) {
    return false;
  }
  bool has_gamma = false;
  for (u32 component = 0; component < 4; ++component) {
    const u32 source = GetSwizzleSource(title_format, component);
    if (source >= 4) {
      continue;
    }
    if (GetSign(title_format, source) != xenos::TextureSign::kGamma) {
      return false;
    }
    has_gamma = true;
  }
  return has_gamma;
}

u32 GetLargestInteger(u32 title_format) {
  if (((title_format >> kNumFormatShift) & 1) == 0) {
    return 0;
  }
  const u32 bits = GetFixedBits(GetTitleFormat(title_format));
  return bits != 0 ? (1u << bits) - 1 : 0;
}

bool HasTitleValues(u32 title_format, nri::Format format) {
  if ((title_format & kSignAndNumFormatMask) == 0) {
    return true;
  }
  bool bgra = false;
  const HostFormat stored = GetHostFormat(title_format, bgra);
  if (IsDepth(stored) || nri::nriGetFormatProps(GetNRIFormat(stored))->isFloat) {
    return true;
  }
  if (((title_format >> kNumFormatShift) & 1) != 0) {
    return false;
  }
  if (GetSampledFormat(title_format, format) != format ||
      GetLinearFormat(title_format, format) != format ||
      (format == nri::Format::R8_UNORM && RequiresLinearCopy(title_format))) {
    return true;
  }
  for (u32 component = 0; component < 4; ++component) {
    const u32 source = GetSwizzleSource(title_format, component);
    if (source < 4 && GetSign(title_format, source) != xenos::TextureSign::kUnsigned) {
      return false;
    }
  }
  return true;
}

TextureValueRows GetTextureValueRows(const TextureValueSource& source) {
  constexpr TextureValueRow kIdentity;
  TextureValueRows rows;
  rows.scale.fill(kIdentity.scale);
  rows.offset.fill(kIdentity.offset);
  rows.limit.fill(kIdentity.limit);
  if (HasHostValues(source)) {
    return rows;
  }
  const u32 bits = GetFixedBits(source.fetch.format);
  const std::array<ValueComponent, 4> components = GetValueComponents(source);
  for (u32 i = 0; i < 4; ++i) {
    const ValueComponent& component = components[i];
    rows.is_complete &= component.is_complete;
    if (component.IsIdentity()) {
      continue;
    }
    const TextureValueRow row =
        GetTextureValueRow(component.kind, bits, component.largest, component.exponent);
    rows.scale[i] = row.scale;
    rows.offset[i] = row.offset;
    rows.limit[i] = row.limit;
  }
  return rows;
}

TextureValueNeed GetTextureValueNeed(const TextureValueSource& source) {
  if (HasHostValues(source)) {
    return TextureValueNeed::kNone;
  }
  const std::array<ValueComponent, 4> components = GetValueComponents(source);
  if (!std::ranges::all_of(components, &ValueComponent::is_complete)) {
    return TextureValueNeed::kUnsupported;
  }
  return std::ranges::all_of(components, &ValueComponent::IsIdentity) ? TextureValueNeed::kNone
                                                                      : TextureValueNeed::kRows;
}

xenos::TextureFetch GetTextureValueFetch(const xenos::TextureFetch& fetch) {
  xenos::TextureFetch value{};
  value.sign_x = fetch.sign_x;
  value.sign_y = fetch.sign_y;
  value.sign_z = fetch.sign_z;
  value.sign_w = fetch.sign_w;
  value.format = fetch.format;
  value.num_format = fetch.num_format;
  value.swizzle = fetch.swizzle;
  value.exp_adjust = fetch.exp_adjust;
  return value;
}

u32 GetTextureValueSlots(const xenos::ShaderLayout& layout) {
  const auto rows =
      std::ranges::find(layout.constants, "g_TextureValues", &xenos::ShaderLayoutConstant::name);
  if (rows == layout.constants.end() ||
      u64{rows->offset} + rows->size > layout.shared_constants_size) {
    return 0;
  }
  return rows->size / kTextureValueSlotBytes;
}

nri::ComponentMapping GetSwizzle(u32 title_format, HostFormat format, bool bgra) {
  using Swizzle = nri::ComponentSwizzle;
  if (title_format == 0) {
    return {};
  }
  constexpr std::array<Swizzle, 4> kRGBA{Swizzle::R, Swizzle::G, Swizzle::B, Swizzle::A};
  constexpr std::array<Swizzle, 4> kBGRA{Swizzle::B, Swizzle::G, Swizzle::R, Swizzle::A};
  const std::array<Swizzle, 4>& channels = bgra ? kBGRA : kRGBA;
  const auto base =
      rex::xenos::GetBaseFormat(static_cast<xenos::TextureFormat>(title_format & kFormatMask));
  const auto select = [&](u32 component) {
    const u32 source = GetSwizzleSource(title_format, component);
    if (source < 4) {
      return IsDepth(format) ? Swizzle::R : channels[GetStoredTextureComponent(base, source)];
    }
    return source == kSwizzleOne ? Swizzle::ONE : Swizzle::ZERO;
  };
  return {select(0), select(1), select(2), select(3)};
}

nri::BlendFactor GetNRIBlendFactor(xenos::BlendFactor factor) {
  using Source = xenos::BlendFactor;
  using Factor = nri::BlendFactor;
  switch (factor) {
    case Source::kZero:
      return Factor::ZERO;
    case Source::kOne:
      return Factor::ONE;
    case Source::kSrcColor:
      return Factor::SRC_COLOR;
    case Source::kOneMinusSrcColor:
      return Factor::ONE_MINUS_SRC_COLOR;
    case Source::kSrcAlpha:
      return Factor::SRC_ALPHA;
    case Source::kOneMinusSrcAlpha:
      return Factor::ONE_MINUS_SRC_ALPHA;
    case Source::kDstColor:
      return Factor::DST_COLOR;
    case Source::kOneMinusDstColor:
      return Factor::ONE_MINUS_DST_COLOR;
    case Source::kDstAlpha:
      return Factor::DST_ALPHA;
    case Source::kOneMinusDstAlpha:
      return Factor::ONE_MINUS_DST_ALPHA;
    case Source::kConstantColor:
      return Factor::CONSTANT_COLOR;
    case Source::kOneMinusConstantColor:
      return Factor::ONE_MINUS_CONSTANT_COLOR;
    case Source::kConstantAlpha:
      return Factor::CONSTANT_ALPHA;
    case Source::kOneMinusConstantAlpha:
      return Factor::ONE_MINUS_CONSTANT_ALPHA;
    case Source::kSrcAlphaSaturate:
      return Factor::SRC_ALPHA_SATURATE;
  }
  REXGPU_WARN_FIRST(8, "blend factor {} is not supported", static_cast<u32>(factor));
  return Factor::ZERO;
}

nri::BlendOp GetNRIBlendOp(xenos::BlendOp op) {
  switch (op) {
    case xenos::BlendOp::kAdd:
      return nri::BlendOp::ADD;
    case xenos::BlendOp::kSubtract:
      return nri::BlendOp::SUBTRACT;
    case xenos::BlendOp::kMin:
      return nri::BlendOp::MIN;
    case xenos::BlendOp::kMax:
      return nri::BlendOp::MAX;
    case xenos::BlendOp::kRevSubtract:
      return nri::BlendOp::REVERSE_SUBTRACT;
  }
  REXGPU_WARN_FIRST(8, "blend operation {} is not supported", static_cast<u32>(op));
  return nri::BlendOp::ADD;
}

nri::CompareOp GetNRICompareOp(xenos::CompareFunction function) {
  switch (function) {
    case xenos::CompareFunction::kNever:
      return nri::CompareOp::NEVER;
    case xenos::CompareFunction::kLess:
      return nri::CompareOp::LESS;
    case xenos::CompareFunction::kEqual:
      return nri::CompareOp::EQUAL;
    case xenos::CompareFunction::kLessEqual:
      return nri::CompareOp::LESS_EQUAL;
    case xenos::CompareFunction::kGreater:
      return nri::CompareOp::GREATER;
    case xenos::CompareFunction::kNotEqual:
      return nri::CompareOp::NOT_EQUAL;
    case xenos::CompareFunction::kGreaterEqual:
      return nri::CompareOp::GREATER_EQUAL;
    case xenos::CompareFunction::kAlways:
      return nri::CompareOp::ALWAYS;
  }
  return nri::CompareOp::ALWAYS;
}

nri::StencilOp GetNRIStencilOp(xenos::StencilOp op) {
  switch (op) {
    case xenos::StencilOp::kKeep:
      return nri::StencilOp::KEEP;
    case xenos::StencilOp::kZero:
      return nri::StencilOp::ZERO;
    case xenos::StencilOp::kReplace:
      return nri::StencilOp::REPLACE;
    case xenos::StencilOp::kIncrementClamp:
      return nri::StencilOp::INCREMENT_AND_CLAMP;
    case xenos::StencilOp::kDecrementClamp:
      return nri::StencilOp::DECREMENT_AND_CLAMP;
    case xenos::StencilOp::kInvert:
      return nri::StencilOp::INVERT;
    case xenos::StencilOp::kIncrementWrap:
      return nri::StencilOp::INCREMENT_AND_WRAP;
    case xenos::StencilOp::kDecrementWrap:
      return nri::StencilOp::DECREMENT_AND_WRAP;
  }
  return nri::StencilOp::KEEP;
}

bool IsDepth(HostFormat format) {
  return format == HostFormat::kD24S8 || format == HostFormat::kD32F ||
         format == HostFormat::kD32FS8;
}

}  // namespace rex::gpu::xd3d
