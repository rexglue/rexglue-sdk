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

/** A class of textures and an instruction that fetches them. */
struct TextureClass {
  /** A fetch constant of the class. */
  std::array<u32, 6> words = {};
  gpu::TextureFetchForm form;
};

/** The HLSL expressions that a call of a class function takes. */
struct TextureClassArguments {
  std::string_view texture_index;
  std::array<std::string_view, 6> words;
  std::array<std::string_view, 2> coordinate;
  std::array<std::string_view, 2> pixel;
  /** The horizontal gradient of x and of y, then the vertical one. */
  std::array<std::string_view, 4> gradients;
  std::string_view register_lod;
  /** The `uint4` variable that takes the result. */
  std::string_view result;
};

/**
 * Writes the block that calls `rexFetchClass<index>`. The function writes to scalar variables,
 * because SPIR-V takes no component of a vector as an out parameter.
 */
inline std::string RenderTextureClassCall(u32 index, const gpu::TextureFetchForm& form,
                                          const TextureClassArguments& arguments) {
  std::string text =
      std::format("{{ uint classX = 0u, classY = 0u, classZ = 0u, classW = 0u; rexFetchClass{}({}",
                  index, arguments.texture_index);
  const auto add = [&text](std::span<const std::string_view> values) {
    for (const std::string_view value : values) {
      text.append(", ").append(value);
    }
  };
  for (size_t word = 0; word < arguments.words.size(); ++word) {
    if (gpu::fetch::kTextureDataMasks[word] != 0) {
      add({&arguments.words[word], 1});
    }
  }
  add(arguments.coordinate);
  if (form.has_computed_lod && form.has_register_gradients) {
    add(arguments.gradients);
  } else if (form.has_computed_lod) {
    add(arguments.pixel);
  }
  if (form.has_register_lod) {
    add({&arguments.register_lod, 1});
  }
  for (u32 component = 0; component < 4; ++component) {
    if (form.result_mask & (1u << component)) {
      text += std::format(", class{}", "XYZW"[component]);
    }
  }
  return text + std::format("); {} = uint4(classX, classY, classZ, classW); }}", arguments.result);
}

/** Writes the functions `rexFetchClass0`, `rexFetchClass1` and the following ones of a list of
 * classes. */
inline std::string RenderTextureClassFunctions(std::span<const TextureClass> classes) {
  std::string text;
  for (u32 i = 0; i < classes.size(); ++i) {
    text += gpu::RenderTextureClassFunction(i, classes[i].words, classes[i].form);
  }
  return text;
}

/**
 * Writes a switch over the functions of a list of classes.
 *
 * @param selector The HLSL expression of the index of the class.
 */
inline std::string RenderTextureClassSwitch(std::string_view selector,
                                            std::span<const TextureClass> classes,
                                            const TextureClassArguments& arguments) {
  std::string text = std::format("    switch ({})\n    {{\n", selector);
  for (u32 i = 0; i < classes.size(); ++i) {
    text += std::format("    case {}u:\n        {}\n        break;\n", i,
                        RenderTextureClassCall(i, classes[i].form, arguments));
  }
  return text + "    default:\n        break;\n    }\n";
}

}  // namespace rex::test
