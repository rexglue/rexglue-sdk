/**
 * @file        tests/unit/gpu/test_layout.h
 * @brief       The reference layout that the tests of the console results start from.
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

/** Returns the reference layout with exact vertex math and every texture slot exact. */
inline rex::xenos::ShaderBindingLayout MakeTestLayout() {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.accuracy.vertex_math = rex::xenos::Accuracy::kExact;
  layout.accuracy.textures = rex::xenos::Accuracy::kExact;
  return layout;
}

}  // namespace shader_test
