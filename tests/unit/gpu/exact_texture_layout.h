/**
 * @file        tests/unit/gpu/exact_texture_layout.h
 * @brief       The reference layout with exact texture reads, for the tests of the exact functions.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "shadergen/shader_binding_layout.h"

namespace shader_test {

/** Returns the reference layout with every texture slot exact. */
inline rex::xenos::ShaderBindingLayout MakeExactTextureLayout() {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.exact_textures = true;
  return layout;
}

}  // namespace shader_test
