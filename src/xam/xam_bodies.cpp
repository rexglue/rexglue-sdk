#include "xam/xam_bodies.h"

#include <vector>

namespace rex::xam {

namespace {

XAMBodyRegistrar* g_first = nullptr;
XAMBodyRegistrar* g_last = nullptr;

}  // namespace

std::span<const XAMExport> XAMExports::GetExports() const {
  static const std::vector<XAMExport> kBodies = [] {
    std::vector<XAMExport> collected;
    for (const XAMBodyRegistrar* registrar = g_first; registrar; registrar = registrar->next_) {
      collected.push_back(registrar->body_);
    }
    return collected;
  }();
  return kBodies;
}

XAMBodyRegistrar::XAMBodyRegistrar(std::string_view name, PPCFunc* function) noexcept
    : body_{name, function} {
  (g_last ? g_last->next_ : g_first) = this;
  g_last = this;
}

}  // namespace rex::xam
