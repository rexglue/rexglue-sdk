/**
 * @file        xenos/shader/shader_container.h
 * @brief       Parser for the compiled shader container
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Container layout derived from XenosRecomp's shader.h and constant_table.h
 *              (hedge-dev and contributors, 2025, MIT license).
 */

#pragma once

#include <span>
#include <string_view>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::xenos {

/** The type of the shader a container holds. */
enum class ShaderContainerType : u8 {
  kVertex,
  kPixel,
};

/** The register set of a constant table entry. */
enum class ConstantRegisterSet : u8 {
  kBool,
  kInt,
  kFloat,
  kSampler,
};

/** The semantic of a vertex element or an interpolator, in the order of the Direct3D 9 usages. */
enum class ShaderUsage : u8 {
  kPosition,
  kBlendWeight,
  kBlendIndices,
  kNormal,
  kPointSize,
  kTexCoord,
  kTangent,
  kBinormal,
  kTessFactor,
  kPositionT,
  kColor,
  kFog,
  kDepth,
  kSample,
};

/** Bits of ShaderContainer::GetPixelOutputs. */
inline constexpr u32 kPixelOutputColor0 = 0x1;
inline constexpr u32 kPixelOutputColor1 = 0x2;
inline constexpr u32 kPixelOutputColor2 = 0x4;
inline constexpr u32 kPixelOutputColor3 = 0x8;
inline constexpr u32 kPixelOutputDepth = 0x10;

/**
 * One entry of the constant table. The register index is in the same space as the register
 * indexes in the microcode, so a pixel shader has no base offset here.
 */
struct ShaderConstant {
  /** The name, a view into the bytes the container was parsed from. */
  std::string_view name;
  ConstantRegisterSet register_set = ConstantRegisterSet::kFloat;
  u16 register_index = 0;
  u16 register_count = 0;
};

/** A literal float definition. */
struct ShaderFloatLiteral {
  /**
   * The register index as stored, in float4 units. A pixel shader stores it with a base of 256,
   * so use ShaderContainer::GetFloatLiteralRegister for the register the microcode reads.
   */
  u16 register_index = 0;
  /** The number of floats as stored. */
  u16 float_count = 0;
  /** The IEEE bits of the floats, rounded up to whole float4 registers. */
  std::vector<u32> values;
};

/** A literal int definition. */
struct ShaderIntLiteral {
  /**
   * The register index as stored, as a register file offset in bytes from 8992 for the first
   * int4. Use ShaderContainer::GetIntLiteralRegister for the index of the first int4.
   */
  u16 register_index = 0;
  /** One word per int4. The x, y, z and w values are the bytes of the word from the least
   * significant byte up, each a signed 8 bit value. */
  std::vector<u32> values;
};

/** A literal bool definition, which changes bits of the words that hold the bool constants. */
struct ShaderBoolLiteral {
  /** A new value for one word, which is (old value & mask) | value. */
  struct Word {
    u32 mask = 0;
    u32 value = 0;
  };
  /**
   * The register index as stored, as a register file offset in bytes, 8960 for the first word of a
   * vertex shader and 8976 for the first word of a pixel shader.
   */
  u16 register_index = 0;
  /** One entry for each word of 32 bool constants. */
  std::vector<Word> words;
};

/** An element of the vertex shader input. */
struct ShaderVertexElement {
  ShaderUsage usage = ShaderUsage::kPosition;
  u8 usage_index = 0;
  /** The fetch address the element maps to. */
  u16 address = 0;
};

/** An interpolator written by a vertex shader or read by a pixel shader. */
struct ShaderInterpolator {
  ShaderUsage usage = ShaderUsage::kPosition;
  u8 usage_index = 0;
  /** The shader register the interpolator maps to. */
  u8 register_index = 0;
};

/**
 * One compiled vertex or pixel shader as the shader compiler writes it. The container holds the
 * microcode, the constant table, literal definitions and the vertex and interpolator lists.
 */
class ShaderContainer {
 public:
  /**
   * Parses one container. Every offset and count is checked against the bytes, and a malformed
   * container is an error value that names the field that was wrong. The constant table names
   * view the bytes, so the caller keeps them alive for as long as the container is used.
   *
   * @param bytes The bytes of the container, which may be followed by other data.
   * @return The parsed container, or an error naming the field that is wrong.
   */
  [[nodiscard]] static Result<ShaderContainer> Parse(std::span<const u8> bytes);

  /**
   * Returns the declared size of a container, which is the virtual size plus the physical size of
   * its header. Parse and the shader hash use it, so the hash covers the same bytes the container
   * holds.
   *
   * @param bytes The bytes of the container, which may be followed by other data.
   * @return The declared size, or an error when the flags lack the container magic or the size does
   *         not fit the header and the bytes.
   */
  [[nodiscard]] static Result<u64> GetDeclaredSize(std::span<const u8> bytes);

  /**
   * Tests the flags word of the container without parsing anything else.
   *
   * @param bytes The bytes to test.
   * @return True when the bytes start with the container flags.
   */
  [[nodiscard]] static bool HasContainerFlags(std::span<const u8> bytes);

  /** Returns the shader type. */
  [[nodiscard]] ShaderContainerType GetType() const { return type_; }

  /** Returns the size of the container in bytes, the virtual part followed by the physical part. */
  [[nodiscard]] u32 GetSize() const { return static_cast<u32>(bytes_.size()); }

  /**
   * Returns the XXH3 64 hash of the container bytes. The range starts at the first byte of the
   * container and runs for the virtual size plus the physical size from the header, so bytes
   * after the container do not change it.
   */
  [[nodiscard]] u64 GetHash() const;

  /**
   * Returns the microcode words as stored, in big endian byte order. The span is what the shader
   * constructor accepts with a big endian source.
   */
  [[nodiscard]] std::span<const u32> GetMicrocode() const { return microcode_; }

  /** Returns the constant table, empty when the container has none. */
  [[nodiscard]] std::span<const ShaderConstant> GetConstants() const { return constants_; }

  /** Returns the literal float definitions. */
  [[nodiscard]] std::span<const ShaderFloatLiteral> GetFloatLiterals() const {
    return float_literals_;
  }

  /**
   * Returns the index within the 256 float registers of the shader of the first register of a
   * float literal. It is the stored index minus 256 for a pixel shader, and the stored index for a
   * vertex shader. It is negative for a pixel literal stored below 256.
   *
   * @param literal An entry of GetFloatLiterals.
   * @return The register index the microcode uses.
   */
  [[nodiscard]] i32 GetFloatLiteralRegister(const ShaderFloatLiteral& literal) const {
    return i32{literal.register_index} - (type_ == ShaderContainerType::kPixel ? 256 : 0);
  }

  /**
   * Returns the index of the first int4 of an int literal, which is (stored index - 8992) / 4 for
   * both shader types. It is negative for an index stored below 8992.
   *
   * @param literal An entry of GetIntLiterals.
   * @return The int register index of the first value.
   */
  [[nodiscard]] static i32 GetIntLiteralRegister(const ShaderIntLiteral& literal) {
    return (i32{literal.register_index} - 8992) / 4;
  }

  /**
   * Reports whether the container declares a float register, by a constant table entry or by a
   * literal.
   *
   * @param index The register index within the 256 float registers of the shader, as the microcode
   * reads it.
   * @return True when a float constant covers the register or a float literal defines it.
   */
  [[nodiscard]] bool CoversFloatRegister(u32 index) const;

  /** Returns the literal int definitions. */
  [[nodiscard]] std::span<const ShaderIntLiteral> GetIntLiterals() const { return int_literals_; }

  /** Returns the literal bool definitions. */
  [[nodiscard]] std::span<const ShaderBoolLiteral> GetBoolLiterals() const {
    return bool_literals_;
  }

  /** Returns the vertex elements, empty for a pixel shader. */
  [[nodiscard]] std::span<const ShaderVertexElement> GetVertexElements() const {
    return vertex_elements_;
  }

  /** Returns the interpolators the vertex shader writes or the pixel shader reads. */
  [[nodiscard]] std::span<const ShaderInterpolator> GetInterpolators() const {
    return interpolators_;
  }

  /**
   * Returns the register that the shader header names for the pixel position and facing, the byte
   * at bits 8 to 15 of the fourth header word. The meaning is not verified beyond the register
   * number, and it is 0 for a vertex shader.
   */
  [[nodiscard]] u8 GetPixelPositionRegister() const { return pixel_position_register_; }

  /** Returns the pixel outputs as a mask of the kPixelOutput bits, 0 for a vertex shader. */
  [[nodiscard]] u32 GetPixelOutputs() const { return pixel_outputs_; }

 private:
  ShaderContainerType type_ = ShaderContainerType::kVertex;
  std::span<const u8> bytes_;
  std::vector<u32> microcode_;
  std::vector<ShaderConstant> constants_;
  std::vector<ShaderFloatLiteral> float_literals_;
  std::vector<ShaderIntLiteral> int_literals_;
  std::vector<ShaderBoolLiteral> bool_literals_;
  std::vector<ShaderVertexElement> vertex_elements_;
  std::vector<ShaderInterpolator> interpolators_;
  u32 pixel_outputs_ = 0;
  u8 pixel_position_register_ = 0;
};

}  // namespace rex::xenos
