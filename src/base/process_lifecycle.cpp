#include <atomic>

#include <rex/module.h>

#include "base/app_state.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <timeapi.h>
#endif

namespace rex {
namespace {

std::atomic<IInterfaceFactory*> g_api_factory{nullptr};
std::atomic<u64> g_interface_generation{0};

}  // namespace

namespace detail {

#if REX_PLATFORM_WIN32
void BeginTimerResolution() {
  timeBeginPeriod(1);
}

void EndTimerResolution() {
  timeEndPeriod(1);
}
#else
void BeginTimerResolution() {}

void EndTimerResolution() {}
#endif

IInterfaceFactory* GetAppInterfaceFactory() {
  return g_api_factory.load();
}

const std::atomic<u64>& GetAppInterfaceCounter() {
  return g_interface_generation;
}

void ResetAppInterfaces() {
  g_interface_generation.fetch_add(1);
}

void SetAPIFactory(IInterfaceFactory* factory) {
  g_api_factory.store(factory);
  ResetAppInterfaces();
}

}  // namespace detail
}  // namespace rex
