#include <rex/app/title_app.h>
#include <rex/kernel/recompiled_module.h>

const rex::ppc::PPCImage kPPCImageConfig{};

rex::kernel::RecompiledModule& GetRecompiledModule() {
  static rex::kernel::RecompiledModule module("foo", kPPCImageConfig);
  return module;
}

class FooApp : public rex::app::TitleApp {
 public:
  FooApp() : TitleApp("foo", GetRecompiledModule()) {}
};

REX_TITLE_APP(FooApp)
