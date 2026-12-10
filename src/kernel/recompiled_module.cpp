#include <rex/kernel/recompiled_module.h>

namespace rex::kernel {

RecompiledModule::RecompiledModule(std::string_view name, const ppc::PPCImage& image)
    : name_(name), image_(image) {}

RecompiledModule::~RecompiledModule() = default;

std::string_view RecompiledModule::GetName() const {
  return name_;
}

Result<void> RecompiledModule::Connect(IInterfaceFactory&) {
  return Ok();
}

void RecompiledModule::Disconnect() {}

Result<void> RecompiledModule::Init() {
  return Ok();
}

void RecompiledModule::Shutdown() {}

IInterface* RecompiledModule::QueryInterface(std::string_view name, u32 version) {
  return FindModuleInterface<IRecompiledImage>(*this, name, version);
}

const ppc::PPCImage& RecompiledModule::GetImage() const {
  return image_;
}

Result<void> RecompiledModule::AttachTitle(TitleRuntime&) {
  return Ok();
}

void RecompiledModule::DetachTitle(TitleRuntime&) {}

}  // namespace rex::kernel
