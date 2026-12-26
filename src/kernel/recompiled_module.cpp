#include <rex/kernel/recompiled_module.h>

namespace rex::kernel {

RecompiledModule::RecompiledModule(std::string_view name, const ppc::PPCImage& image)
    : name_(name), image_(image) {}

RecompiledModule::~RecompiledModule() = default;

const ModuleName& RecompiledModule::GetName() const {
  return name_;
}

const ppc::PPCImage& RecompiledModule::GetImage() const {
  return image_;
}

Result<void> RecompiledModule::AttachTitle(TitleRuntime&) {
  return Ok();
}

void RecompiledModule::DetachTitle(TitleRuntime&) {}

}  // namespace rex::kernel
