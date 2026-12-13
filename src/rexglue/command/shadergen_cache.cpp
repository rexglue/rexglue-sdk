/**
 * @file        rexglue/command/shadergen_cache.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "shadergen_cache.h"

#include <algorithm>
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

struct Layout {
  u32 offset = 0;
  u32 size = 0;
};

/** Where each object of one target starts among the decoded objects, and their decoded size. */
struct Section {
  std::vector<Layout> objects;
  u32 size = 0;
};

rex::Error MakeShaderError(u64 hash, std::string_view what) {
  return rex::Error(rex::ErrorCategory::kFormat, std::format("shader {:016X}: {}", hash, what));
}

const std::vector<u8>& GetObject(const CompiledShader& shader, ShaderTarget target) {
  return target == ShaderTarget::kDXIL ? shader.dxil : shader.spirv;
}

rex::Result<Section> MakeSection(const std::vector<const CompiledShader*>& shaders,
                                 ShaderTarget target) {
  Section section;
  u64 end = 0;
  for (const CompiledShader* shader : shaders) {
    const std::vector<u8>& object = GetObject(*shader, target);
    const u64 offset = (end + kObjectAlignment - 1) & ~(kObjectAlignment - 1);
    const u64 object_end = offset + object.size();
    if (object_end > std::numeric_limits<u32>::max()) {
      return rex::Err<Section>(MakeShaderError(
          shader->hash, std::format("the decoded {} objects pass 4 GiB",
                                    target == ShaderTarget::kDXIL ? "DXIL" : "SPIR-V")));
    }
    section.objects.push_back({static_cast<u32>(offset), static_cast<u32>(object.size())});
    end = object_end;
  }
  section.size = static_cast<u32>(end);
  return section;
}

std::vector<u8> MakeDXILContent(const std::vector<const CompiledShader*>& shaders,
                                const Section& section) {
  std::vector<u8> content(section.size, 0);
  for (size_t i = 0; i < shaders.size(); ++i) {
    std::copy(shaders[i]->dxil.begin(), shaders[i]->dxil.end(),
              content.begin() + section.objects[i].offset);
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

rex::Result<std::vector<u8>> MakeSPIRVContent(const std::vector<const CompiledShader*>& shaders) {
  std::vector<u8> content;
  for (const CompiledShader* shader : shaders) {
    if (shader->spirv.empty()) {
      AppendLittleEndian32(content, 0);
      continue;
    }
    smolv::ByteArray encoded;
    if (!smolv::Encode(shader->spirv.data(), shader->spirv.size(), encoded,
                       smolv::kEncodeFlagNone) ||
        !DecodesTo(encoded, shader->spirv)) {
      return rex::Err<std::vector<u8>>(
          MakeShaderError(shader->hash, "smol-v cannot encode the SPIR-V module"));
    }
    if (encoded.size() > std::numeric_limits<u32>::max()) {
      return rex::Err<std::vector<u8>>(
          MakeShaderError(shader->hash, "the smol-v module passes 4 GiB"));
    }
    AppendLittleEndian32(content, static_cast<u32>(encoded.size()));
    content.insert(content.end(), encoded.begin(), encoded.end());
    while (content.size() % kObjectAlignment != 0) {
      content.push_back(0);
    }
  }
  return content;
}

rex::Result<std::vector<u8>> Compress(const std::vector<u8>& content) {
  if (content.empty()) {
    return std::vector<u8>();
  }
  const std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> context(ZSTD_createCCtx(),
                                                                     &ZSTD_freeCCtx);
  if (!context) {
    return rex::Err<std::vector<u8>>(rex::ErrorCategory::kMemory,
                                     "the zstd compression context cannot be created");
  }
  for (const auto& [parameter, value] :
       {std::pair{ZSTD_c_compressionLevel, kCompressionLevel}, std::pair{ZSTD_c_checksumFlag, 1},
        std::pair{ZSTD_c_contentSizeFlag, 1}}) {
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

std::string RenderSource(const ShaderCacheFiles& files) {
  std::string out;
  out += "// Generated by rexglue shadergen build. Do not edit.\n";
  out += std::format("// Shaders: {}, DXIL bytes: {}, SPIR-V bytes: {}\n\n", files.entries.size(),
                     files.dxil_size, files.spirv_size);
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

  if (files.entries.empty()) {
    out += "constexpr rex::xenos::ShaderCacheEntry kEntries[1] = {};\n\n";
  } else {
    out += std::format("constexpr rex::xenos::ShaderCacheEntry kEntries[{}] = {{\n",
                       files.entries.size());
    for (const rex::xenos::ShaderCacheEntry& entry : files.entries) {
      out += std::format(
          "    {{0x{:016X}, rex::xenos::ShaderType::{}, 0x{:X}, {}, {}, {}, {}}},\n", entry.hash,
          entry.type == rex::xenos::ShaderType::kVertex ? "kVertex" : "kPixel", entry.spec_mask,
          entry.dxil_offset, entry.dxil_size, entry.spirv_offset, entry.spirv_size);
    }
    out += "};\n\n";
  }
  out += "}  // namespace\n\n";
  out += "#if defined(__clang__)\n";
  out += "#pragma clang diagnostic pop\n";
  out += "#endif\n\n";
  out += "namespace rex::xenos::detail {\n\n";
  out += "const ShaderCache& GetShaderCache() {\n";
  out += std::format(
      "  static const ShaderCache cache(std::span<const ShaderCacheEntry>(kEntries, {}),\n"
      "                                 ShaderBlock{{std::span<const u8>(kDXIL, {}), {}}},\n"
      "                                 ShaderBlock{{std::span<const u8>(kSPIRV, {}), {}}});\n",
      files.entries.size(), files.dxil.size(), files.dxil_size, files.spirv.size(),
      files.spirv_size);
  out += "  return cache;\n";
  out += "}\n\n";
  out += "}  // namespace rex::xenos::detail\n";
  return out;
}

}  // namespace

rex::Result<ShaderCacheFiles> RenderShaderCache(const std::vector<CompiledShader>& shaders,
                                                const std::vector<ShaderTarget>& targets) {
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
  rex::Result<Section> dxil = MakeSection(dxil_shaders, ShaderTarget::kDXIL);
  if (!dxil) {
    return rex::Err<ShaderCacheFiles>(dxil.error());
  }
  rex::Result<Section> spirv = MakeSection(spirv_shaders, ShaderTarget::kSPIRV);
  if (!spirv) {
    return rex::Err<ShaderCacheFiles>(spirv.error());
  }
  rex::Result<std::vector<u8>> spirv_content = MakeSPIRVContent(spirv_shaders);
  if (!spirv_content) {
    return rex::Err<ShaderCacheFiles>(spirv_content.error());
  }
  rex::Result<std::vector<u8>> dxil_frame = Compress(MakeDXILContent(dxil_shaders, *dxil));
  if (!dxil_frame) {
    return rex::Err<ShaderCacheFiles>(dxil_frame.error());
  }
  rex::Result<std::vector<u8>> spirv_frame = Compress(*spirv_content);
  if (!spirv_frame) {
    return rex::Err<ShaderCacheFiles>(spirv_frame.error());
  }

  ShaderCacheFiles files;
  files.dxil = std::move(*dxil_frame);
  files.spirv = std::move(*spirv_frame);
  files.dxil_size = dxil->size;
  files.spirv_size = spirv->size;
  files.entries.reserve(sorted.size());
  for (size_t i = 0; i < sorted.size(); ++i) {
    const CompiledShader& shader = *sorted[i];
    const Layout dxil_object = dxil->objects.empty() ? Layout{} : dxil->objects[i];
    const Layout spirv_object = spirv->objects.empty() ? Layout{} : spirv->objects[i];
    files.entries.push_back({shader.hash,
                             shader.type == ShaderContainerType::kVertex
                                 ? rex::xenos::ShaderType::kVertex
                                 : rex::xenos::ShaderType::kPixel,
                             shader.spec_mask, dxil_object.offset, dxil_object.size,
                             spirv_object.offset, spirv_object.size});
  }
  files.source = RenderSource(files);
  return files;
}

}  // namespace rexglue::cli
