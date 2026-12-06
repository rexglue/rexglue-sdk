#include "kernel/stfs_device_registry.h"

#include <algorithm>
#include <mutex>

#include <rex/string/text.h>

namespace rex::kernel {

u64 STFSDeviceRegistry::RenewSerial(std::string_view volume_path) {
  std::lock_guard lock(mutex_);
  const u64 serial = next_serial_++;
  volumes_[string::utf8_lower_ascii(volume_path)].serial = serial;
  return serial;
}

u64 STFSDeviceRegistry::GetSerial(std::string_view volume_path) const {
  std::lock_guard lock(mutex_);
  const auto it = volumes_.find(string::utf8_lower_ascii(volume_path));
  return it == volumes_.end() ? 0 : it->second.serial;
}

void STFSDeviceRegistry::SetDevice(std::string_view volume_path, u32 device_object) {
  std::lock_guard lock(mutex_);
  volumes_[string::utf8_lower_ascii(volume_path)].device_object = device_object;
}

void STFSDeviceRegistry::SetDevicePath(std::string_view volume_path, std::string_view device_path) {
  std::lock_guard lock(mutex_);
  volumes_[string::utf8_lower_ascii(volume_path)].device_path = std::string(device_path);
}

std::string STFSDeviceRegistry::GetDevicePath(std::string_view volume_path) const {
  std::lock_guard lock(mutex_);
  const auto it = volumes_.find(string::utf8_lower_ascii(volume_path));
  return it == volumes_.end() ? std::string() : it->second.device_path;
}

std::optional<std::string> STFSDeviceRegistry::FindVolume(u32 device_object) const {
  if (!device_object) {
    return std::nullopt;
  }
  std::lock_guard lock(mutex_);
  for (const auto& [path, volume] : volumes_) {
    if (volume.device_object == device_object) {
      return path;
    }
  }
  return std::nullopt;
}

void STFSDeviceRegistry::AddLock(std::string_view device_path) {
  std::lock_guard lock(mutex_);
  locks_.emplace_back(std::this_thread::get_id(), string::utf8_lower_ascii(device_path));
}

bool STFSDeviceRegistry::RemoveLock(std::string_view device_path) {
  const std::string key = string::utf8_lower_ascii(device_path);
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find(locks_, std::pair{std::this_thread::get_id(), key});
  if (it == locks_.end()) {
    return false;
  }
  locks_.erase(it);
  return true;
}

std::vector<std::string> STFSDeviceRegistry::TakeLocks() {
  const std::thread::id self = std::this_thread::get_id();
  std::vector<std::string> taken;
  std::lock_guard lock(mutex_);
  std::erase_if(locks_, [&](auto& held) {
    if (held.first != self) {
      return false;
    }
    taken.push_back(std::move(held.second));
    return true;
  });
  return taken;
}

void STFSDeviceRegistry::Reset() {
  std::lock_guard lock(mutex_);
  volumes_.clear();
  locks_.clear();
}

}  // namespace rex::kernel
