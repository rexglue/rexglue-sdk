/**
 * @file        gpu/xenos/host/vulkan/vulkan_device_fault.h
 * @brief       Driver fault description from VK_EXT_device_fault after the device is lost.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include "gpu/xenos/host/vulkan/api.h"

namespace rex {
namespace gpu {
namespace vulkan {

inline const char* GetDeviceFaultAddressTypeName(const VkDeviceFaultAddressTypeEXT type) {
  switch (type) {
    case VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT:
      return "none";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT:
      return "read-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT:
      return "write-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT:
      return "execute-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT:
      return "instruction-pointer-unknown";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT:
      return "instruction-pointer-invalid";
    case VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT:
      return "instruction-pointer-fault";
    default:
      return "unknown";
  }
}

namespace device_fault_detail {
/** A driver string, which may lack a terminator within its array. */
template <size_t N>
std::string_view BoundedString(const char (&text)[N]) {
  const std::string_view view(text, N);
  return view.substr(0, view.find('\0'));
}
}  // namespace device_fault_detail

/** Log lines for a fault report, the address and vendor arrays holding the counted entries. */
inline std::vector<std::string> FormatDeviceFaultReport(const VkDeviceFaultCountsEXT& counts,
                                                        const VkDeviceFaultInfoEXT& info) {
  using device_fault_detail::BoundedString;
  const u32 address_count = info.pAddressInfos ? counts.addressInfoCount : 0;
  const u32 vendor_count = info.pVendorInfos ? counts.vendorInfoCount : 0;
  std::vector<std::string> lines;
  lines.reserve(1 + address_count + vendor_count);
  lines.push_back(std::format("VK_EXT_device_fault: \"{}\", {} address(es), {} vendor fault(s)",
                              BoundedString(info.description), address_count, vendor_count));
  for (u32 i = 0; i < address_count; ++i) {
    const VkDeviceFaultAddressInfoEXT& address = info.pAddressInfos[i];
    lines.push_back(std::format("  fault address 0x{:016X} (precision 0x{:X}) {}",
                                address.reportedAddress, address.addressPrecision,
                                GetDeviceFaultAddressTypeName(address.addressType)));
  }
  for (u32 i = 0; i < vendor_count; ++i) {
    const VkDeviceFaultVendorInfoEXT& vendor = info.pVendorInfos[i];
    lines.push_back(std::format("  vendor fault code 0x{:X} data 0x{:016X} \"{}\"",
                                vendor.vendorFaultCode, vendor.vendorFaultData,
                                BoundedString(vendor.description)));
  }
  return lines;
}

/**
 * Queries the fault of a lost device in two calls (counts, then the arrays, without the vendor
 * binary) and returns its log lines, or one line saying why the query failed.
 */
inline std::vector<std::string> QueryDeviceFaultReport(
    const VkDevice device, const PFN_vkGetDeviceFaultInfoEXT get_device_fault_info) {
  VkDeviceFaultCountsEXT counts = {};
  counts.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
  VkResult result = get_device_fault_info(device, &counts, nullptr);
  if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
    return {std::format("VK_EXT_device_fault: failed to query the fault counts ({})",
                        static_cast<i32>(result))};
  }
  std::vector<VkDeviceFaultAddressInfoEXT> address_infos(counts.addressInfoCount);
  std::vector<VkDeviceFaultVendorInfoEXT> vendor_infos(counts.vendorInfoCount);
  VkDeviceFaultInfoEXT info = {};
  info.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
  info.pAddressInfos = address_infos.empty() ? nullptr : address_infos.data();
  info.pVendorInfos = vendor_infos.empty() ? nullptr : vendor_infos.data();
  info.pVendorBinaryData = nullptr;
  counts.vendorBinarySize = 0;
  result = get_device_fault_info(device, &counts, &info);
  // VK_INCOMPLETE: more entries or vendor binary data than were requested.
  if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
    return {std::format("VK_EXT_device_fault: failed to query the fault info ({})",
                        static_cast<i32>(result))};
  }
  counts.addressInfoCount =
      std::min(counts.addressInfoCount, static_cast<u32>(address_infos.size()));
  counts.vendorInfoCount = std::min(counts.vendorInfoCount, static_cast<u32>(vendor_infos.size()));
  return FormatDeviceFaultReport(counts, info);
}

}  // namespace vulkan
}  // namespace gpu
}  // namespace rex
