/**
 * @file        tests/unit/kernel/stfs_device_registry_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "rex_test.h"

#include "kernel/stfs_device_registry.h"

namespace {

using rex::kernel::STFSDeviceRegistry;

constexpr std::string_view kVolume = "\\Device\\Harddisk0\\Cache0";
constexpr std::string_view kVolumeUpper = "\\DEVICE\\HARDDISK0\\CACHE0";
constexpr std::string_view kVolumeKey = "\\device\\harddisk0\\cache0";

}  // namespace

REX_TEST_CASE("A volume keeps the serial and device of its last StfsCreateDevice", "[kernel]") {
  STFSDeviceRegistry devices;
  CHECK(devices.GetSerial(kVolume) == 0);
  const rex::u64 first = devices.RenewSerial(kVolume);
  const rex::u64 second = devices.RenewSerial(kVolumeUpper);
  CHECK(first > 0);
  CHECK(second != first);
  CHECK(devices.GetSerial(kVolumeKey) == second);
  devices.SetDevice(kVolume, 0x82000100);
  CHECK(devices.FindVolume(0x82000100) == std::string(kVolumeKey));
  CHECK_FALSE(devices.FindVolume(0x82000200));
  devices.Reset();
  CHECK(devices.GetSerial(kVolume) == 0);
  CHECK_FALSE(devices.FindVolume(0x82000100));
}

REX_TEST_CASE("The lock counts of a thread are taken only by that thread", "[kernel]") {
  STFSDeviceRegistry devices;
  devices.AddLock(kVolume);
  devices.AddLock(kVolume);
  std::vector<std::string> other_taken;
  bool other_removed = true;
  std::jthread other([&] {
    other_removed = devices.RemoveLock(kVolume);
    other_taken = devices.TakeLocks();
  });
  other.join();
  CHECK_FALSE(other_removed);
  CHECK(other_taken.empty());
  CHECK(devices.RemoveLock(kVolume));
  CHECK(devices.TakeLocks() == std::vector<std::string>{std::string(kVolumeKey)});
  CHECK(devices.TakeLocks().empty());
}
