/**
 * @file        kernel/recompiled_module.h
 * @brief       The module form of the recompiled code of a title
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <string_view>

#include <rex/module.h>
#include <rex/platform.h>
#include <rex/ppc/image.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::kernel {

class TitleRuntime;

/** The recompiled code of a title, as a module serves it to the runtime. */
REX_DECLARE_INTERFACE(IRecompiledImage, 2)
/**
 * Returns the image that codegen wrote for the code.
 *
 * @return The image, valid as long as the module.
 */
  virtual const ppc::PPCImage& GetImage() const = 0;

  /**
   * Runs as the last step of TitleRuntime::Load, with guest memory mapped.
   *
   * @param title The runtime that loaded the code.
   * @return Ok, or an error that fails Load.
   */
  [[nodiscard]] virtual Result<void> AttachTitle(TitleRuntime& title) = 0;

  /**
   * Runs in TitleRuntime::Unload after every guest thread stopped, with guest memory mapped, only
   * after an AttachTitle that succeeded. REX_RUNTIME() returns null here. Use the runtime given.
   *
   * @param title The runtime that unloads.
   */
  virtual void DetachTitle(TitleRuntime& title) = 0;
};

/**
 * A module that serves IRecompiledImage over the image codegen wrote. Derive from it to run code
 * at Init, Shutdown, AttachTitle and DetachTitle. An instance must have static storage duration.
 * A derived class that serves more interfaces lists IRecompiledImage in its REX_MODULE_SERVES and
 * returns RecompiledModule::QueryInterface for a name it does not serve itself.
 */
class REX_KERNEL_API RecompiledModule : public IModule, public IRecompiledImage {
 public:
  REX_MODULE_SERVES(IRecompiledImage)

  /**
   * @param name The module name. The module that codegen writes takes the project name.
   * @param image The image that codegen wrote. The module keeps a copy.
   */
  RecompiledModule(std::string_view name, const ppc::PPCImage& image);
  ~RecompiledModule() override;

  std::string_view GetName() const override;
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;
  IInterface* QueryInterface(std::string_view name, u32 version) override;

  const ppc::PPCImage& GetImage() const override;
  [[nodiscard]] Result<void> AttachTitle(TitleRuntime& title) override;
  void DetachTitle(TitleRuntime& title) override;

 private:
  std::string name_;
  ppc::PPCImage image_;
};

}  // namespace rex::kernel
