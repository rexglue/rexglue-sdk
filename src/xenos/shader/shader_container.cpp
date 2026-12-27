/**
 * @remarks     Container layout derived from XenosRecomp's shader.h and constant_table.h
 *              (hedge-dev and contributors, 2025, MIT license).
 */

#include "xenos/shader/shader_container.h"

#include <cstring>
#include <format>
#include <limits>
#include <string>

#include <rex/hash.h>

namespace rex::xenos {

namespace {

constexpr u32 kFlagsMask = 0xFFFFFF00;
constexpr u32 kFlagsMagic = 0x102A1100;
constexpr u32 kFlagsVertex = 0x1;
constexpr u64 kHeaderSize = 0x24;
constexpr u64 kConstantTableHeaderSize = 4 + 28;
constexpr u64 kConstantInfoSize = 20;
constexpr u64 kDefinitionTableHeaderSize = 20;
constexpr u64 kVertexShaderHeaderSize = 0x24;
constexpr u64 kPixelShaderHeaderSize = 0x20;
constexpr u32 kMaxUsage = static_cast<u32>(ShaderUsage::kSample);
/** The float4 registers of one stage. */
constexpr i64 kStageFloatRegisters = 256;

/** Reads big endian words of a byte range that the caller checked. */
class Reader {
 public:
  explicit Reader(std::span<const u8> bytes) : bytes_(bytes) {}

  bool CanRead(u64 offset, u64 length) const {
    return offset <= bytes_.size() && length <= bytes_.size() - offset;
  }

  u32 ReadU32(u64 offset) const {
    be_u32 value;
    std::memcpy(&value, bytes_.data() + offset, sizeof(value));
    return value.Get();
  }

  u16 ReadU16(u64 offset) const {
    be_u16 value;
    std::memcpy(&value, bytes_.data() + offset, sizeof(value));
    return value.Get();
  }

 private:
  std::span<const u8> bytes_;
};

Error MakeError(const std::string& message) {
  return Error(ErrorCategory::kFormat, "shader container: " + message);
}

Result<ConstantRegisterSet> DecodeRegisterSet(u16 value) {
  switch (value) {
    case 0:
      return ConstantRegisterSet::kBool;
    case 1:
      return ConstantRegisterSet::kInt;
    case 2:
      return ConstantRegisterSet::kFloat;
    case 3:
      return ConstantRegisterSet::kSampler;
    default:
      return Err<ConstantRegisterSet>(
          MakeError(std::format("constant register set {} is not known", value)));
  }
}

}  // namespace

bool ShaderContainer::HasContainerFlags(std::span<const u8> bytes) {
  if (bytes.size() < sizeof(u32)) {
    return false;
  }
  return (Reader(bytes).ReadU32(0) & kFlagsMask) == kFlagsMagic;
}

bool ShaderContainer::CoversFloatRegister(u32 index) const {
  for (const ShaderConstant& constant : constants_) {
    if (constant.register_set == ConstantRegisterSet::kFloat && index >= constant.register_index &&
        index < u32{constant.register_index} + constant.register_count) {
      return true;
    }
  }
  const i64 target = index;
  for (const ShaderFloatLiteral& literal : float_literals_) {
    const i64 first = GetFloatLiteralRegister(literal);
    if (target >= first && target < first + (i64{literal.float_count} + 3) / 4) {
      return true;
    }
  }
  return false;
}

u64 ShaderContainer::GetHash() const {
  return HashXXH3(bytes_);
}

Result<u64> ShaderContainer::GetDeclaredSize(std::span<const u8> bytes) {
  if (bytes.size() < kHeaderSize) {
    return Err<u64>(MakeError(
        std::format("the header needs {} bytes and the data has {}", kHeaderSize, bytes.size())));
  }
  const Reader header_reader(bytes);
  const u32 flags = header_reader.ReadU32(0);
  if ((flags & kFlagsMask) != kFlagsMagic) {
    return Err<u64>(
        MakeError(std::format("the flags 0x{:08X} do not carry the container magic", flags)));
  }
  const u64 virtual_size = header_reader.ReadU32(4);
  const u64 physical_size = header_reader.ReadU32(8);
  const u64 data_size = virtual_size + physical_size;
  if (data_size < kHeaderSize || data_size > bytes.size() ||
      data_size > std::numeric_limits<u32>::max()) {
    return Err<u64>(MakeError(
        std::format("the virtual size {} and physical size {} do not fit the {} data bytes",
                    virtual_size, physical_size, bytes.size())));
  }
  return data_size;
}

Result<ShaderContainer> ShaderContainer::Parse(std::span<const u8> bytes) {
  auto fail = [](const std::string& message) { return Err<ShaderContainer>(MakeError(message)); };

  auto declared = GetDeclaredSize(bytes);
  if (!declared) {
    return Err<ShaderContainer>(declared.error());
  }
  const u64 data_size = *declared;
  const Reader header_reader(bytes);
  const u32 flags = header_reader.ReadU32(0);
  const u64 virtual_size = header_reader.ReadU32(4);
  const u32 constant_table_offset = header_reader.ReadU32(0x10);
  const u32 definition_table_offset = header_reader.ReadU32(0x14);
  const u32 shader_offset = header_reader.ReadU32(0x18);

  ShaderContainer container;
  container.bytes_ = bytes.first(data_size);
  container.type_ =
      (flags & kFlagsVertex) ? ShaderContainerType::kVertex : ShaderContainerType::kPixel;
  const Reader reader(container.bytes_);
  const bool is_vertex = container.type_ == ShaderContainerType::kVertex;

  if (constant_table_offset != 0) {
    if (!reader.CanRead(constant_table_offset, kConstantTableHeaderSize)) {
      return fail(
          std::format("the constant table at offset {} is truncated", constant_table_offset));
    }
    const u64 table = u64{constant_table_offset} + 4;
    const u32 constant_count = reader.ReadU32(table + 12);
    const u32 info_offset = reader.ReadU32(table + 16);
    const u64 info_start = table + info_offset;
    if (!reader.CanRead(info_start, u64{constant_count} * kConstantInfoSize)) {
      return fail(std::format("the {} constant entries at offset {} run past the end of the data",
                              constant_count, info_start));
    }
    container.constants_.reserve(constant_count);
    for (u32 i = 0; i < constant_count; ++i) {
      const u64 entry = info_start + u64{i} * kConstantInfoSize;
      const u32 name_offset = reader.ReadU32(entry);
      auto register_set = DecodeRegisterSet(reader.ReadU16(entry + 4));
      if (!register_set) {
        return Err<ShaderContainer>(register_set.error());
      }
      const u64 name_start = table + name_offset;
      if (!reader.CanRead(name_start, 1)) {
        return fail(
            std::format("the name of constant {} at offset {} is outside the data", i, name_start));
      }
      const auto* name_bytes = reinterpret_cast<const char*>(container.bytes_.data()) + name_start;
      const size_t name_room = container.bytes_.size() - name_start;
      const auto* name_end = static_cast<const char*>(std::memchr(name_bytes, 0, name_room));
      if (!name_end) {
        return fail(std::format("the name of constant {} is not terminated", i));
      }
      ShaderConstant constant;
      constant.name = std::string_view(name_bytes, static_cast<size_t>(name_end - name_bytes));
      constant.register_set = *register_set;
      constant.register_index = reader.ReadU16(entry + 6);
      constant.register_count = reader.ReadU16(entry + 8);
      container.constants_.push_back(constant);
    }
  }

  if (definition_table_offset != 0) {
    if (!reader.CanRead(definition_table_offset, kDefinitionTableHeaderSize)) {
      return fail(
          std::format("the definition table at offset {} is truncated", definition_table_offset));
    }
    u64 position = u64{definition_table_offset} + kDefinitionTableHeaderSize;
    const u64 table_end = position + reader.ReadU32(u64{definition_table_offset} + 16);
    if (table_end > container.bytes_.size()) {
      return fail(std::format("the definition table size runs to offset {}, past the {} data bytes",
                              table_end, container.bytes_.size()));
    }
    while (true) {
      if (position + 4 > table_end) {
        return fail("the float literal list is not terminated");
      }
      const u32 head = reader.ReadU32(position);
      if (head == 0) {
        break;
      }
      if (position + 8 > table_end) {
        return fail(std::format("the float literal at offset {} is truncated", position));
      }
      ShaderFloatLiteral literal;
      literal.register_index = static_cast<u16>(head >> 16);
      literal.float_count = static_cast<u16>(head & 0xFFFF);
      const u64 register_count = (u64{literal.float_count} + 3) / 4;
      // A stage has 256 float registers, which also bounds the memory of one entry.
      if (literal.float_count > kStageFloatRegisters * 4 ||
          i64{container.GetFloatLiteralRegister(literal)} + static_cast<i64>(register_count) >
              kStageFloatRegisters) {
        return fail(
            std::format("the float literal at offset {} runs past the float registers", position));
      }
      const u64 values_offset = virtual_size + reader.ReadU32(position + 4);
      if (!reader.CanRead(values_offset, register_count * 16)) {
        return fail(std::format("the values of the float literal at offset {} run past the data",
                                position));
      }
      literal.values.reserve(register_count * 4);
      for (u64 i = 0; i < register_count * 4; ++i) {
        literal.values.push_back(reader.ReadU32(values_offset + i * 4));
      }
      container.float_literals_.push_back(std::move(literal));
      position += 8;
    }
    position += 4;
    // The int and bool lists end at an entry without words or at the end of the table.
    while (position + 4 <= table_end) {
      const u32 head = reader.ReadU32(position);
      const u64 count = head & 0xFFFF;
      position += 4;
      if (count == 0) {
        break;
      }
      if (position + count * 4 > table_end) {
        return fail(std::format("the int literal at offset {} runs past the definition table",
                                position - 4));
      }
      ShaderIntLiteral literal;
      literal.register_index = static_cast<u16>(head >> 16);
      literal.values.reserve(count);
      for (u64 i = 0; i < count; ++i, position += 4) {
        literal.values.push_back(reader.ReadU32(position));
      }
      container.int_literals_.push_back(std::move(literal));
    }
    while (position + 4 <= table_end) {
      const u32 head = reader.ReadU32(position);
      const u64 count = head & 0xFFFF;
      position += 4;
      if (count == 0) {
        break;
      }
      if (count % 2 != 0 || position + count * 4 > table_end) {
        return fail(std::format(
            "the bool literal at offset {} has {} words, which do not fit the definition table",
            position - 4, count));
      }
      ShaderBoolLiteral literal;
      literal.register_index = static_cast<u16>(head >> 16);
      literal.words.reserve(count / 2);
      for (u64 i = 0; i < count; i += 2, position += 8) {
        literal.words.push_back(
            {.mask = reader.ReadU32(position), .value = reader.ReadU32(position + 4)});
      }
      container.bool_literals_.push_back(std::move(literal));
    }
  }

  const u64 shader_header_size = is_vertex ? kVertexShaderHeaderSize : kPixelShaderHeaderSize;
  if (!reader.CanRead(shader_offset, shader_header_size)) {
    return fail(std::format("the shader header at offset {} is truncated", shader_offset));
  }
  const u64 microcode_offset = virtual_size + reader.ReadU32(u64{shader_offset});
  const u64 microcode_size = reader.ReadU32(u64{shader_offset} + 4);
  if (microcode_size % 4 != 0) {
    return fail(std::format("the microcode size {} is not a multiple of 4", microcode_size));
  }
  if (!reader.CanRead(microcode_offset, microcode_size)) {
    return fail(std::format("the microcode at offset {} with {} bytes runs past the data",
                            microcode_offset, microcode_size));
  }
  container.microcode_.resize(microcode_size / 4);
  if (microcode_size != 0) {
    std::memcpy(container.microcode_.data(), container.bytes_.data() + microcode_offset,
                microcode_size);
  }

  const u32 interpolator_count = (reader.ReadU32(u64{shader_offset} + 0x14) >> 5) & 0x1F;
  container.pixel_position_register_ =
      static_cast<u8>((reader.ReadU32(u64{shader_offset} + 0xC) >> 8) & 0xFF);
  const u32 list_skip = reader.ReadU32(u64{shader_offset} + 0x18);
  u32 element_count = 0;
  u64 list_base = u64{shader_offset} + shader_header_size;
  if (is_vertex) {
    element_count = reader.ReadU32(u64{shader_offset} + 0x1C);
  } else {
    container.pixel_outputs_ = reader.ReadU32(u64{shader_offset} + 0x1C);
  }
  const u64 list_words = u64{element_count} + interpolator_count;
  // Only a vertex shader skips words before its lists. A pixel shader reads them from the header
  // end.
  const u64 list_start = list_base + (is_vertex ? u64{list_skip} * 4 : 0);
  if (!reader.CanRead(list_start, list_words * 4)) {
    return fail(
        std::format("the {} vertex elements and {} interpolators at offset {} run past the data",
                    element_count, interpolator_count, list_start));
  }
  container.vertex_elements_.reserve(element_count);
  for (u32 i = 0; i < element_count; ++i) {
    const u32 value = reader.ReadU32(list_start + u64{i} * 4);
    const u32 usage = (value >> 12) & 0xF;
    if (usage > kMaxUsage) {
      return fail(std::format("the usage {} of vertex element {} is not known", usage, i));
    }
    ShaderVertexElement element;
    element.address = static_cast<u16>(value & 0xFFF);
    element.usage = static_cast<ShaderUsage>(usage);
    element.usage_index = static_cast<u8>((value >> 16) & 0xF);
    container.vertex_elements_.push_back(element);
  }
  container.interpolators_.reserve(interpolator_count);
  for (u32 i = 0; i < interpolator_count; ++i) {
    const u32 value = reader.ReadU32(list_start + (u64{element_count} + i) * 4);
    const u32 usage = (value >> 4) & 0xF;
    if (usage > kMaxUsage) {
      return fail(std::format("the usage {} of interpolator {} is not known", usage, i));
    }
    ShaderInterpolator interpolator;
    interpolator.usage_index = static_cast<u8>(value & 0xF);
    interpolator.usage = static_cast<ShaderUsage>(usage);
    interpolator.register_index = static_cast<u8>((value >> 8) & 0xF);
    container.interpolators_.push_back(interpolator);
  }
  return container;
}

}  // namespace rex::xenos
