/**
 * @file        kernel/stfs_device_registry.h
 * @brief       The STFS devices a title created over cache partitions
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/platform/lock_order.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::kernel {

/**
 * The STFS devices a title created over cache partitions, keyed by the volume path. Each device is
 * a memory mount of its own at the device name.
 */
class STFSDeviceRegistry : public NonCopyable {
 public:
  /** Gives a volume a new serial, above 0, and returns it. */
  u64 RenewSerial(std::string_view volume_path);

  /** Returns the serial of a volume, 0 when it has none. */
  [[nodiscard]] u64 GetSerial(std::string_view volume_path) const;

  /** Sets the guest address of the device object of a volume. */
  void SetDevice(std::string_view volume_path, u32 device_object);

  /** Sets the mount path of the device of a volume. */
  void SetDevicePath(std::string_view volume_path, std::string_view device_path);

  /** Returns the mount path of the device of a volume, empty when it has none. */
  [[nodiscard]] std::string GetDevicePath(std::string_view volume_path) const;

  /** Returns the volume path of a device object, empty when the address is no device. */
  [[nodiscard]] std::optional<std::string> FindVolume(u32 device_object) const;

  /** Counts one mount lock that the calling thread took on the mount of a device. */
  void AddLock(std::string_view device_path);

  /**
   * Removes one count of AddLock of the calling thread on the mount of a device.
   *
   * @return False when the calling thread holds no count on the mount.
   */
  bool RemoveLock(std::string_view device_path);

  /**
   * Removes every count of the calling thread.
   *
   * @return The device mount path once for each count removed.
   */
  [[nodiscard]] std::vector<std::string> TakeLocks();

  /** Removes every volume and every count. */
  void Reset();

 private:
  struct Volume {
    u64 serial = 0;
    u32 device_object = 0;
    std::string device_path; /**< The mount path of the device, empty before the first device. */
  };

  mutable platform::RankedMutex mutex_{platform::LockRank::kLeaf};
  std::unordered_map<std::string, Volume> volumes_; /**< Keyed by the lowercase volume path. */
  /** The lowercase device mount path of each lock count, keyed by the thread that holds it. */
  std::vector<std::pair<std::thread::id, std::string>> locks_;
  u64 next_serial_ = 1;
};

}  // namespace rex::kernel
