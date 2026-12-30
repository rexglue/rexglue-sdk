#include "xam/xam_state.h"

#include <atomic>

#include <rex/assert.h>
#include <rex/module.h>
#include <rex/logging/log_category.h>
#include <rex/xam/title_lifecycle.h>
#include <rex/kernel/object/notification_broadcaster.h>

#include "xam/app/xam_apps.h"

namespace rex::xam {

namespace {

constexpr u32 kXNotificationSystemInputDevicesChanged = 0x00000012;

std::atomic<XAMState*> g_current{nullptr};

template <typename T>
T& Require() {
  T* found = REX_INTERFACE(T);
  REX_ASSERT(found != nullptr);
  return *found;
}

}  // namespace

XAMState* FindCurrentXAM() {
  return g_current.load(std::memory_order_acquire);
}

XAMState& CurrentXAM() {
  XAMState* state = FindCurrentXAM();
  REX_ASSERT(state != nullptr);
  return *state;
}

const XAMTitle& CurrentTitle() {
  return CurrentXAM().GetTitle();
}

XAMTitle::XAMTitle(const XAMKernelInterfaces& title)
    : XAMKernelInterfaces(title),
      objects(Require<kernel::IObjectTable>()),
      threads(Require<kernel::IThreadRegistry>()),
      modules(Require<kernel::IModuleRegistry>()),
      notifier(Require<kernel::INotificationBroadcaster>()),
      overlapped_dispatcher(Require<kernel::IOverlappedDispatcher>()) {}

XAMState::XAMState(const XAMKernelInterfaces& title) : title_(title) {
  xam_app_manager_ = std::make_unique<rex::xam::XAMAppManager>();
  user_profile_ = std::make_unique<rex::xam::UserProfile>();
  content_manager_ = std::make_unique<ContentManager>(title_, *user_profile_);
  user_profile_->SetContentManager(*content_manager_,
                                   [this] { return content_manager_->GetTitleID(); });
  achievement_manager_ = std::make_unique<AchievementManager>();
  xam_app_manager_->RegisterApp(std::make_unique<apps::XMPApp>(title_));
  xam_app_manager_->RegisterApp(std::make_unique<apps::XGIApp>(title_, *achievement_manager_));
  xam_app_manager_->RegisterApp(std::make_unique<apps::XLiveBaseApp>(title_));
  xam_app_manager_->RegisterApp(std::make_unique<apps::XAMApp>(title_, *content_manager_));
  g_current.store(this, std::memory_order_release);
}

XAMState::~XAMState() {
  XAMState* self = this;
  g_current.compare_exchange_strong(self, nullptr, std::memory_order_acq_rel);
  std::lock_guard lock(heap_mutex_);
  for (const auto& block : heap_blocks_) {
    title_.heap.Free(block.first);
  }
  heap_blocks_.clear();
}

u32 XAMState::GetTitleID() const {
  return content_manager_->GetTitleID();
}

std::unique_ptr<rex::filesystem::IXDBFTitleData> XAMState::OpenTitleXDBF() const {
  return content_manager_->GetTitleXDBF();
}

void XAMState::ReleaseApps() {
  xam_app_manager_.reset();
}

u32 XAMState::AllocHeap(u32 size) {
  const u32 address = title_.heap.Alloc(size);
  if (address) {
    std::lock_guard lock(heap_mutex_);
    heap_blocks_.insert_or_assign(address, size);
  }
  return address;
}

bool XAMState::FreeHeap(u32 address) {
  {
    std::lock_guard lock(heap_mutex_);
    if (heap_blocks_.erase(address) == 0) {
      return false;
    }
  }
  title_.heap.Free(address);
  return true;
}

void XAMState::AttachInput(rex::hid::IInputSystem* input) {
  kernel::INotificationBroadcaster& notifier = title_.notifier;
  input_ = input;
  if (input_) {
    pad_watch_ = input_->AddPadConnectionListener([&notifier](u32, bool) {
      notifier.BroadcastNotification(kXNotificationSystemInputDevicesChanged, 0);
    });
  } else {
    REXHID_INFO("no input system is attached, the title sees no pads");
  }
}

void XAMState::DetachInput() {
  pad_watch_ = {};
  input_ = nullptr;
}

}  // namespace rex::xam
