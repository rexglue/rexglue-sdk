/**
 * @file        tests/unit/kernel/image_module_test.cpp
 * @brief       RecompiledModule and the image selection of TitleRuntime::Load
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/kernel/recompiled_module.h>

#include "base/module_group.h"
#include "kernel/title_image.h"

REX_TEST_CASE("RecompiledModule serves IRecompiledImage with its image", "[kernel]") {
  rex::kernel::RecompiledModule module("demo", rex::test::MakeTitleImage());
  CHECK(module.GetName() == "demo");
  auto* served = static_cast<rex::kernel::IRecompiledImage*>(
      module.QueryInterface(rex::kernel::IRecompiledImage::kInterface.name,
                            rex::kernel::IRecompiledImage::kInterface.version));
  REQUIRE(served != nullptr);
  CHECK(served->GetImage().code_base == rex::test::kTitleEntry);
  CHECK(served->GetImage().image_base == rex::test::kTitleImageBase);
  CHECK(module.QueryInterface("rex.kernel.IUnknownExample", 1) == nullptr);
}

REX_TEST_CASE("RecompiledModule joins a module group and the group finds IRecompiledImage",
              "[kernel]") {
  rex::kernel::RecompiledModule module("demo", rex::test::MakeTitleImage());
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  auto* found = group.Get<rex::kernel::IRecompiledImage>();
  REQUIRE(found != nullptr);
  CHECK(found == static_cast<rex::kernel::IRecompiledImage*>(&module));
  CHECK(found->GetImage().code_base == rex::test::kTitleEntry);
}
