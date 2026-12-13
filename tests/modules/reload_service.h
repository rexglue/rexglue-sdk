#pragma once

#include <rex/module.h>

#include <memory>

namespace rex::test {

/** An object the reload module hands out. Its destructor runs code of the module library. */
class IReloadObject {
 public:
  virtual ~IReloadObject() = default;
};

REX_DECLARE_INTERFACE(IReloadService, 1)
  virtual int GetConnectCount() const = 0;
  virtual int GetDestroyedCount() const = 0;
  virtual std::unique_ptr<IReloadObject> MakeObject() = 0;
};

}  // namespace rex::test
