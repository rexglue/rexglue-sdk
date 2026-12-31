/**
 * @file        shadergen/shadergen_cache.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen_cache.h"

#include <algorithm>
#include <charconv>
#include <format>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

#include <smolv.h>
#include <zstd.h>

namespace rexglue::cli {

namespace {

using rex::u32;
using rex::u64;
using rex::u8;
using rex::xenos::ShaderContainerType;

constexpr u64 kObjectAlignment = 4;
constexpr int kCompressionLevel = 22;
constexpr int kMetalCompressionLevel = 19;
/** The window of a Metal frame, 128 MiB. */
constexpr int kMetalWindowLog = 27;

struct Layout {
  u32 offset = 0;
  u32 size = 0;
};

/** Where each object of one target starts among the decoded objects, and their decoded size. */
struct Section {
  std::vector<Layout> objects;
  /** The objects without the alpha test, at offset 0 with size 0 for a shader with none. */
  std::vector<Layout> no_alpha_test;
  u32 size = 0;
};

rex::Error MakeShaderError(u64 hash, std::string_view what) {
  return rex::Error(rex::ErrorCategory::kFormat, std::format("shader {:016X}: {}", hash, what));
}

const std::vector<u8>& GetObject(const CompiledShader& shader, ShaderTarget target) {
  switch (target) {
    case ShaderTarget::kDXIL:
      return shader.dxil;
    case ShaderTarget::kSPIRV:
      return shader.spirv;
    case ShaderTarget::kMetal:
      break;
  }
  return shader.metal;
}

const std::vector<u8>& GetNoAlphaTestObject(const CompiledShader& shader, ShaderTarget target) {
  switch (target) {
    case ShaderTarget::kDXIL:
      return shader.dxil_no_alpha_test;
    case ShaderTarget::kSPIRV:
      return shader.spirv_no_alpha_test;
    case ShaderTarget::kMetal:
      break;
  }
  return shader.metal_no_alpha_test;
}

const char* GetObjectsName(ShaderTarget target) {
  switch (target) {
    case ShaderTarget::kDXIL:
      return "DXIL objects";
    case ShaderTarget::kSPIRV:
      return "SPIR-V objects";
    case ShaderTarget::kMetal:
      break;
  }
  return "Metal libraries";
}

rex::Result<Section> MakeSection(const std::vector<const CompiledShader*>& shaders,
                                 ShaderTarget target) {
  Section section;
  u64 end = 0;
  const auto place = [&](const CompiledShader& shader,
                         const std::vector<u8>& object) -> rex::Result<Layout> {
    const u64 offset = (end + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    const u64 object_end = offset + object.size();
    if (object_end > std::numeric_limits<u32>::max()) {
      return rex::Err<Layout>(MakeShaderError(
          shader.hash, std::format("the decoded {} pass 4 GiB", GetObjectsName(target))));
    }
    end = object_end;
    return Layout{static_cast<u32>(offset), static_cast<u32>(object.size())};
  };
  for (const CompiledShader* shader : shaders) {
    const rex::Result<Layout> first = place(*shader, GetObject(*shader, target));
    if (!first) {
      return rex::Err<Section>(first.error());
    }
    section.objects.push_back(*first);
    Layout second;
    if (const std::vector<u8>& object = GetNoAlphaTestObject(*shader, target); !object.empty()) {
      const rex::Result<Layout> placed = place(*shader, object);
      if (!placed) {
        return rex::Err<Section>(placed.error());
      }
      second = *placed;
    }
    section.no_alpha_test.push_back(second);
  }
  section.size = static_cast<u32>(end);
  return section;
}

/** Puts the objects of a target at their offsets. */
std::vector<u8> MakeContent(const std::vector<const CompiledShader*>& shaders,
                            const Section& section, ShaderTarget target) {
  std::vector<u8> content(section.size, 0);
  for (size_t i = 0; i < shaders.size(); ++i) {
    const std::vector<u8>& first = GetObject(*shaders[i], target);
    std::copy(first.begin(), first.end(), content.begin() + section.objects[i].offset);
    const std::vector<u8>& second = GetNoAlphaTestObject(*shaders[i], target);
    std::copy(second.begin(), second.end(), content.begin() + section.no_alpha_test[i].offset);
  }
  return content;
}

void AppendLittleEndian32(std::vector<u8>& bytes, u32 value) {
  const rex::LE<u32> stored(value);
  const auto* begin = reinterpret_cast<const u8*>(&stored);
  bytes.insert(bytes.end(), begin, begin + sizeof(stored));
}

bool DecodesTo(const smolv::ByteArray& encoded, const std::vector<u8>& module) {
  if (smolv::GetDecodedBufferSize(encoded.data(), encoded.size()) != module.size()) {
    return false;
  }
  std::vector<u8> decoded(module.size());
  return smolv::Decode(encoded.data(), encoded.size(), decoded.data(), decoded.size()) &&
         decoded == module;
}

/**
 * Adds the size of the encoding of a module, the encoding and the padding to the stream. A shader
 * without the module adds the size 0.
 */
rex::Result<void> AppendModule(std::vector<u8>& content, u64 hash, const std::vector<u8>& module,
                               std::string_view variant) {
  if (module.empty()) {
    AppendLittleEndian32(content, 0);
    return {};
  }
  smolv::ByteArray encoded;
  if (!smolv::Encode(module.data(), module.size(), encoded, smolv::kEncodeFlagNone) ||
      !DecodesTo(encoded, module)) {
    return rex::Err<void>(
        MakeShaderError(hash, std::format("smol-v cannot encode the SPIR-V module{}", variant)));
  }
  if (encoded.size() > std::numeric_limits<u32>::max()) {
    return rex::Err<void>(
        MakeShaderError(hash, std::format("the smol-v module{} passes 4 GiB", variant)));
  }
  AppendLittleEndian32(content, static_cast<u32>(encoded.size()));
  content.insert(content.end(), encoded.begin(), encoded.end());
  while (content.size() % kObjectAlignment != 0) {
    content.push_back(0);
  }
  return {};
}

rex::Result<std::vector<u8>> MakeSPIRVContent(const std::vector<const CompiledShader*>& shaders) {
  std::vector<u8> content;
  for (const CompiledShader* shader : shaders) {
    rex::Result<void> added = AppendModule(content, shader->hash, shader->spirv, "");
    if (added) {
      added = AppendModule(content, shader->hash, shader->spirv_no_alpha_test,
                           " without the alpha test");
    }
    if (!added) {
      return rex::Err<std::vector<u8>>(added.error());
    }
  }
  return content;
}

rex::Result<std::vector<u8>> Compress(const std::vector<u8>& content, ShaderTarget target) {
  if (content.empty()) {
    return std::vector<u8>();
  }
  const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(ZSTD_createCCtx(),
                                                                     &ZSTD_freeCCtx);
  if (!context) {
    return rex::Err<std::vector<u8>>(rex::ErrorCategory::kMemory,
                                     "the zstd compression context cannot be created");
  }
  std::vector<std::pair<ZSTD_cParameter, int>> parameters = {
      {ZSTD_c_compressionLevel, kCompressionLevel},
      {ZSTD_c_checksumFlag, 1},
      {ZSTD_c_contentSizeFlag, 1}};
  if (target == ShaderTarget::kMetal) {
    parameters[0].second = kMetalCompressionLevel;
    parameters.emplace_back(ZSTD_c_windowLog, kMetalWindowLog);
  }
  for (const auto& [parameter, value] : parameters) {
    const size_t result = ZSTD_CCtx_setParameter(context.get(), parameter, value);
    if (ZSTD_isError(result)) {
      return rex::Err<std::vector<u8>>(
          rex::ErrorCategory::kCompression,
          std::format("the zstd parameter {} cannot be set: {}", static_cast<int>(parameter),
                      ZSTD_getErrorName(result)));
    }
  }
  std::vector<u8> frame(ZSTD_compressBound(content.size()));
  const size_t written =
      ZSTD_compress2(context.get(), frame.data(), frame.size(), content.data(), content.size());
  if (ZSTD_isError(written)) {
    return rex::Err<std::vector<u8>>(
        rex::ErrorCategory::kCompression,
        std::format("the shader cache cannot be compressed: {}", ZSTD_getErrorName(written)));
  }
  frame.resize(written);
  return frame;
}

/** Declares the array of one target, which embeds its frame file, or one byte when it has none. */
void AppendFrame(std::string& out, const char* name, const char* file, size_t size) {
  if (size == 0) {
    out += std::format("constexpr u8 {}[1] = {{0}};\n\n", name);
    return;
  }
  out += std::format("constexpr u8 {}[{}] = {{\n#embed \"{}\"\n}};\n\n", name, size, file);
}

/** The register space in a register text such as "b2, space10", 0 when it names none. */
u32 GetRegisterSpace(std::string_view register_text) {
  constexpr std::string_view kSpace = "space";
  u32 space = 0;
  if (const size_t at = register_text.find(kSpace); at != std::string_view::npos) {
    const std::string_view digits = register_text.substr(at + kSpace.size());
    std::from_chars(digits.data(), digits.data() + digits.size(), space);
  }
  return space;
}

/** Declares the arrays of the shader layout and the ShaderLayout named kLayout. */
void AppendLayout(std::string& out, const rex::xenos::ShaderBindingLayout& layout) {
  u32 shared_constants_size = 0;
  if (!layout.shared_constants.empty()) {
    out += std::format("constexpr rex::xenos::ShaderLayoutConstant kConstants[{}] = {{\n",
                       layout.shared_constants.size());
    for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
      const u32 size = rex::xenos::GetSharedConstantSize(constant);
      shared_constants_size =
          std::max(shared_constants_size, (constant.offset + size + 15) / 16 * 16);
      out += std::format("    {{\"{}\", {}, {}}},\n", constant.name, constant.offset, size);
    }
    out += "};\n\n";
  }
  if (!layout.vertex_inputs.empty()) {
    out += std::format("constexpr rex::xenos::ShaderVertexInput kInputs[{}] = {{\n",
                       layout.vertex_inputs.size());
    for (const rex::xenos::VertexInputBinding& input : layout.vertex_inputs) {
      out += std::format(
          "    {{{}, {}, {}, {}}},\n", static_cast<u32>(input.usage), input.usage_index,
          input.location,
          input.wrapper.contains(rex::xenos::kVertexInputDecoderName) ? "true" : "false");
    }
    out += "};\n\n";
  }
  u64 converted_vertex_format_mask = 0;
  for (const rex::xenos::VertexFormat format : layout.vertex_formats) {
    converted_vertex_format_mask |= u64{1} << static_cast<u32>(format);
  }
  out += std::format(
      "constexpr rex::xenos::ShaderLayout kLayout = {{{}, {}, {}, {}, {}, {}, 0x{:X}}};\n\n",
      layout.shared_constants.empty() ? "{}" : "kConstants",
      layout.vertex_inputs.empty() ? "{}" : "kInputs", shared_constants_size,
      layout.descriptor_table_bytes / 4, GetRegisterSpace(layout.shared_cbuffer_register),
      layout.half_pixel_offset, converted_vertex_format_mask);
}

std::string RenderSource(const ShaderCacheFiles& files,
                         const rex::xenos::ShaderBindingLayout* layout) {
  std::string out;
  out += "// Generated by rexglue shadergen build. Do not edit.\n";
  out += std::format("// Shaders: {}, DXIL bytes: {}, SPIR-V bytes: {}, Metal bytes: {}\n\n",
                     files.entries.size(), files.dxil_size, files.spirv_size, files.metal_size);
  out += "#include <rex/xenos/shader_cache.h>\n\n";
  out += std::format(
      "static_assert(rex::xenos::kShaderCacheFormat == {},\n"
      "              \"this shader cache source was generated for another shader cache format, run "
      "the codegen step again\");\n\n",
      rex::xenos::kShaderCacheFormat);
  // #embed is a C23 feature that Clang accepts in C++ as an extension.
  out += "#if defined(__clang__)\n";
  out += "#pragma clang diagnostic push\n";
  out += "#pragma clang diagnostic ignored \"-Wc23-extensions\"\n";
  out += "#endif\n\n";
  out += "namespace {\n\n";
  out += "using rex::u8;\n\n";
  AppendFrame(out, "kDXIL", kShaderCacheDXILFileName, files.dxil.size());
  AppendFrame(out, "kSPIRV", kShaderCacheSPIRVFileName, files.spirv.size());
  AppendFrame(out, "kMetal", kShaderCacheMetalFileName, files.metal.size());
  if (layout) {
    AppendLayout(out, *layout);
  }

  if (files.entries.empty()) {
    out += "constexpr rex::xenos::ShaderCacheEntry kEntries[1] = {};\n\n";
  } else {
    out += std::format("constexpr rex::xenos::ShaderCacheEntry kEntries[{}] = {{\n",
                       files.entries.size());
    for (const rex::xenos::ShaderCacheEntry& entry : files.entries) {
      out += std::format(
          "    {{0x{:016X}, rex::xenos::ShaderType::{}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, "
          "{}, {}, {}, "
          "{}, {}, {}}},\n",
          entry.hash, entry.type == rex::xenos::ShaderType::kVertex ? "kVertex" : "kPixel",
          entry.dxil_offset, entry.dxil_size, entry.spirv_offset, entry.spirv_size,
          entry.vertex_buffer_inputs, entry.dxil_no_alpha_test_offset,
          entry.dxil_no_alpha_test_size, entry.spirv_no_alpha_test_offset,
          entry.spirv_no_alpha_test_size, entry.is_geometry_shader, entry.fetch_constant_textures,
          entry.cube_textures, entry.metal_offset, entry.metal_size,
          entry.metal_no_alpha_test_offset, entry.metal_no_alpha_test_size);
    }
    out += "};\n\n";
  }
  out += "}  // namespace\n\n";
  out += "#if defined(__clang__)\n";
  out += "#pragma clang diagnostic pop\n";
  out += "#endif\n\n";
  out += "namespace rex::xenos {\n\n";
  out += "const ShaderCache& GetShaderCache() {\n";
  out += std::format(
      "  static const ShaderCache cache(std::span<const ShaderCacheEntry>(kEntries, {}),\n"
      "                                 CompressedShaderObjects{{std::span<const u8>(kDXIL, {}), "
      "{}}},\n"
      "                                 CompressedShaderObjects{{std::span<const u8>(kSPIRV, {}), "
      "{}}},\n"
      "                                 CompressedShaderObjects{{std::span<const u8>(kMetal, {}), "
      "{}}}{});\n",
      files.entries.size(), files.dxil.size(), files.dxil_size, files.spirv.size(),
      files.spirv_size, files.metal.size(), files.metal_size, layout ? ", kLayout" : "");
  out += "  return cache;\n";
  out += "}\n\n";
  out += "}  // namespace rex::xenos\n";
  return out;
}

}  // namespace

rex::Result<ShaderCacheFiles> RenderShaderCache(const std::vector<CompiledShader>& shaders,
                                                const std::vector<ShaderTarget>& targets,
                                                const rex::xenos::ShaderBindingLayout* layout) {
  std::vector<const CompiledShader*> sorted;
  sorted.reserve(shaders.size());
  for (const CompiledShader& shader : shaders) {
    sorted.push_back(&shader);
  }
  std::sort(sorted.begin(), sorted.end(),
            [](const CompiledShader* a, const CompiledShader* b) { return a->hash < b->hash; });

  const auto built = [&targets](ShaderTarget target) {
    return std::find(targets.begin(), targets.end(), target) != targets.end();
  };
  std::vector<const CompiledShader*> dxil_shaders;
  std::vector<const CompiledShader*> spirv_shaders;
  if (built(ShaderTarget::kDXIL)) {
    dxil_shaders = sorted;
  }
  if (built(ShaderTarget::kSPIRV)) {
    spirv_shaders = sorted;
  }
  std::vector<const CompiledShader*> metal_shaders;
  if (built(ShaderTarget::kMetal)) {
    metal_shaders = sorted;
  }
  rex::Result<Section> dxil = MakeSection(dxil_shaders, ShaderTarget::kDXIL);
  if (!dxil) {
    return rex::Err<ShaderCacheFiles>(dxil.error());
  }
  rex::Result<Section> spirv = MakeSection(spirv_shaders, ShaderTarget::kSPIRV);
  if (!spirv) {
    return rex::Err<ShaderCacheFiles>(spirv.error());
  }
  rex::Result<Section> metal = MakeSection(metal_shaders, ShaderTarget::kMetal);
  if (!metal) {
    return rex::Err<ShaderCacheFiles>(metal.error());
  }
  rex::Result<std::vector<u8>> spirv_content = MakeSPIRVContent(spirv_shaders);
  if (!spirv_content) {
    return rex::Err<ShaderCacheFiles>(spirv_content.error());
  }
  rex::Result<std::vector<u8>> dxil_frame =
      Compress(MakeContent(dxil_shaders, *dxil, ShaderTarget::kDXIL), ShaderTarget::kDXIL);
  if (!dxil_frame) {
    return rex::Err<ShaderCacheFiles>(dxil_frame.error());
  }
  rex::Result<std::vector<u8>> spirv_frame = Compress(*spirv_content, ShaderTarget::kSPIRV);
  if (!spirv_frame) {
    return rex::Err<ShaderCacheFiles>(spirv_frame.error());
  }
  rex::Result<std::vector<u8>> metal_frame =
      Compress(MakeContent(metal_shaders, *metal, ShaderTarget::kMetal), ShaderTarget::kMetal);
  if (!metal_frame) {
    return rex::Err<ShaderCacheFiles>(metal_frame.error());
  }

  ShaderCacheFiles files;
  files.metal = std::move(*metal_frame);
  files.metal_size = metal->size;
  files.dxil = std::move(*dxil_frame);
  files.spirv = std::move(*spirv_frame);
  files.dxil_size = dxil->size;
  files.spirv_size = spirv->size;
  files.entries.reserve(sorted.size());
  for (size_t i = 0; i < sorted.size(); ++i) {
    const CompiledShader& shader = *sorted[i];
    const Layout dxil_object = dxil->objects.empty() ? Layout{} : dxil->objects[i];
    const Layout spirv_object = spirv->objects.empty() ? Layout{} : spirv->objects[i];
    const Layout dxil_second = dxil->objects.empty() ? Layout{} : dxil->no_alpha_test[i];
    const Layout spirv_second = spirv->objects.empty() ? Layout{} : spirv->no_alpha_test[i];
    const Layout metal_object = metal->objects.empty() ? Layout{} : metal->objects[i];
    const Layout metal_second = metal->objects.empty() ? Layout{} : metal->no_alpha_test[i];
    files.entries.push_back(
        {shader.hash,
         shader.type == ShaderContainerType::kVertex ? rex::xenos::ShaderType::kVertex
                                                     : rex::xenos::ShaderType::kPixel,
         dxil_object.offset, dxil_object.size, spirv_object.offset, spirv_object.size,
         shader.vertex_buffer_inputs, dxil_second.offset, dxil_second.size, spirv_second.offset,
         spirv_second.size, shader.is_geometry_shader, shader.fetch_constant_textures,
         shader.cube_textures, metal_object.offset, metal_object.size, metal_second.offset,
         metal_second.size});
  }
  files.source = RenderSource(files, layout);
  return files;
}

}  // namespace rexglue::cli
