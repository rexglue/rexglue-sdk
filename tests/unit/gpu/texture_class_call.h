/**
 * @file        tests/unit/gpu/texture_class_call.h
 * @brief       The calls of the texture fetch functions of the classes in the shaders of the tests.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <format>
#include <span>
#include <string>
#include <string_view>

#include <rex/types.h>

#include "shadergen/hlsl_texture_class.h"
#include "xenos/shader/texture_fetch_field.h"

namespace rex::test {

/** The HLSL expressions that a call of a class function takes. */
struct TextureClassArguments {
  std::string_view texture_index;
  std::array<std::string_view, 6> words;
  std::array<std::string_view, 2> coordinate;
  std::array<std::string_view, 2> offset;
  std::array<std::string_view, 2> pixel;
  /** The horizontal gradient of x and of y, then the vertical one. */
  std::array<std::string_view, 4> gradients;
  std::string_view register_lod;
  /** The `uint4` variable that takes the result. */
  std::string_view result;
};

/** Writes the call of `rexFetchClass<index>` with the parameters of `fetchTextureClass`. */
inline std::string RenderTextureClassCall(u32 index, const gpu::TextureFetchForm& form) {
  std::string text = std::format("rexFetchClass{}(textureIndex", index);
  for (size_t word = 0; word < 6; ++word) {
    if (gpu::fetch::kTextureDataMasks[word] != 0) {
      text += std::format(", word{}", word);
    }
  }
  text += ", texCoordX, texCoordY";
  if (form.has_offset) {
    text += ", offsetX, offsetY";
  }
  if (form.has_computed_lod) {
    text += form.has_register_gradients ? ", gradientHX, gradientHY, gradientVX, gradientVY"
                                        : ", pixelX, pixelY";
  }
  if (form.has_register_lod) {
    text += ", registerLOD";
  }
  for (u32 component = 0; component < 4; ++component) {
    if (form.result_mask & (1u << component)) {
      text += std::format(", {}", "xyzw"[component]);
    }
  }
  return text + ");";
}

/**
 * Writes the functions `rexFetchClass0`, `rexFetchClass1` and the following ones of a list of
 * classes, and the function `fetchTextureClass` that selects one of them. It is not inlined, as the
 * function of a translated shader that holds them.
 */
inline std::string RenderTextureClassFunctions(std::span<const gpu::TextureClassFunction> classes) {
  std::string text;
  std::string cases;
  for (u32 i = 0; i < classes.size(); ++i) {
    text += gpu::RenderTextureClassFunction(i, classes[i].words, classes[i].form);
    cases += std::format("    case {}u:\n        {}\n        break;\n", i,
                         RenderTextureClassCall(i, classes[i].form));
  }
  return text + R"(
REX_NOINLINE
void fetchTextureClass(uint index, uint textureIndex, uint word0, uint word1, uint word2,
                       uint word3, uint word4, uint word5, uint texCoordX, uint texCoordY,
                       uint offsetX, uint offsetY, float pixelX, float pixelY, uint gradientHX, uint gradientHY,
                       uint gradientVX, uint gradientVY, uint registerLOD, REX_OUT(uint) x,
                       REX_OUT(uint) y, REX_OUT(uint) z, REX_OUT(uint) w)
{
    x = 0u;
    y = 0u;
    z = 0u;
    w = 0u;
    switch (index)
    {
)" + cases +
         "    default:\n        break;\n    }\n}\n";
}

/**
 * Writes the block that calls `fetchTextureClass`. The function writes to scalar variables, because
 * SPIR-V takes no component of a vector as an out parameter.
 *
 * @param selector The HLSL expression of the index of the class.
 */
inline std::string RenderTextureClassFetch(std::string_view selector,
                                           const TextureClassArguments& arguments) {
  std::string text =
      std::format("    {{\n        uint x, y, z, w;\n        fetchTextureClass({}, {}", selector,
                  arguments.texture_index);
  const auto add = [&text](std::span<const std::string_view> values) {
    for (const std::string_view value : values) {
      text.append(", ").append(value);
    }
  };
  add(arguments.words);
  add(arguments.coordinate);
  add(arguments.offset);
  add(arguments.pixel);
  add(arguments.gradients);
  return text + std::format(", {}, x, y, z, w);\n        {} = uint4(x, y, z, w);\n    }}\n",
                            arguments.register_lod, arguments.result);
}

}  // namespace rex::test
