/**
 * @file        tests/unit/gpu/vulkan_device_fault_test.cpp
 * @brief       VK_EXT_device_fault report query and formatting.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/xenos/host/vulkan/vulkan_device_fault.h"

using rex::u32;
using rex::u64;
using rex::gpu::vulkan::FormatDeviceFaultReport;
using rex::gpu::vulkan::GetDeviceFaultAddressTypeName;
using rex::gpu::vulkan::QueryDeviceFaultReport;

namespace {

/** A driver fault the fake vkGetDeviceFaultInfoEXT reports. */
struct FakeFault {
  VkResult counts_result = VK_SUCCESS;
  VkResult info_result = VK_SUCCESS;
  std::string description;
  std::vector<VkDeviceFaultAddressInfoEXT> addresses;
  std::vector<VkDeviceFaultVendorInfoEXT> vendors;
  u64 vendor_binary_size = 0;
  /** Entries added between the two calls, as a driver may record more. */
  u32 extra_addresses_on_info = 0;

  int count_calls = 0;
  int info_calls = 0;
  bool binary_requested = false;
  bool wrong_stype = false;
};

FakeFault* g_fault = nullptr;

void CopyDescription(char (&target)[VK_MAX_DESCRIPTION_SIZE], const std::string& text) {
  const size_t size = std::min(text.size(), size_t(VK_MAX_DESCRIPTION_SIZE - 1));
  std::memcpy(target, text.data(), size);
  target[size] = '\0';
}

VKAPI_ATTR VkResult VKAPI_CALL FakeGetDeviceFaultInfo(VkDevice, VkDeviceFaultCountsEXT* counts,
                                                      VkDeviceFaultInfoEXT* info) {
  FakeFault& fault = *g_fault;
  if (counts->sType != VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT) {
    fault.wrong_stype = true;
  }
  if (!info) {
    ++fault.count_calls;
    if (fault.counts_result != VK_SUCCESS) {
      return fault.counts_result;
    }
    counts->addressInfoCount = static_cast<u32>(fault.addresses.size());
    counts->vendorInfoCount = static_cast<u32>(fault.vendors.size());
    counts->vendorBinarySize = fault.vendor_binary_size;
    return VK_SUCCESS;
  }
  ++fault.info_calls;
  if (info->sType != VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT) {
    fault.wrong_stype = true;
  }
  if (fault.info_result != VK_SUCCESS) {
    return fault.info_result;
  }
  if (counts->vendorBinarySize || info->pVendorBinaryData) {
    fault.binary_requested = true;
  }
  CopyDescription(info->description, fault.description);
  const u32 available_addresses =
      static_cast<u32>(fault.addresses.size()) + fault.extra_addresses_on_info;
  bool incomplete = fault.vendor_binary_size > counts->vendorBinarySize;
  if (counts->addressInfoCount < available_addresses) {
    incomplete = true;
  }
  counts->addressInfoCount = std::min(counts->addressInfoCount, available_addresses);
  for (u32 i = 0; i < counts->addressInfoCount; ++i) {
    info->pAddressInfos[i] =
        i < fault.addresses.size() ? fault.addresses[i] : VkDeviceFaultAddressInfoEXT{};
  }
  counts->vendorInfoCount = std::min(counts->vendorInfoCount, u32(fault.vendors.size()));
  for (u32 i = 0; i < counts->vendorInfoCount; ++i) {
    info->pVendorInfos[i] = fault.vendors[i];
  }
  return incomplete ? VK_INCOMPLETE : VK_SUCCESS;
}

std::vector<std::string> Query(FakeFault& fault) {
  g_fault = &fault;
  std::vector<std::string> lines = QueryDeviceFaultReport(VK_NULL_HANDLE, FakeGetDeviceFaultInfo);
  g_fault = nullptr;
  return lines;
}

VkDeviceFaultVendorInfoEXT MakeVendor(const char* description, u64 code, u64 data) {
  VkDeviceFaultVendorInfoEXT vendor = {};
  CopyDescription(vendor.description, description);
  vendor.vendorFaultCode = code;
  vendor.vendorFaultData = data;
  return vendor;
}

}  // namespace

REX_TEST_CASE("Vulkan device fault address types have names", "[gpu][vulkan]") {
  CHECK(std::string(GetDeviceFaultAddressTypeName(VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT)) ==
        "none");
  CHECK(std::string(GetDeviceFaultAddressTypeName(VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT)) ==
        "read-invalid");
  CHECK(std::string(GetDeviceFaultAddressTypeName(
            VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT)) == "write-invalid");
  CHECK(std::string(GetDeviceFaultAddressTypeName(
            VK_DEVICE_FAULT_ADDRESS_TYPE_EXECUTE_INVALID_EXT)) == "execute-invalid");
  CHECK(std::string(GetDeviceFaultAddressTypeName(
            VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_UNKNOWN_EXT)) ==
        "instruction-pointer-unknown");
  CHECK(std::string(GetDeviceFaultAddressTypeName(
            VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_INVALID_EXT)) ==
        "instruction-pointer-invalid");
  CHECK(std::string(GetDeviceFaultAddressTypeName(
            VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT)) ==
        "instruction-pointer-fault");
  CHECK(std::string(GetDeviceFaultAddressTypeName(VkDeviceFaultAddressTypeEXT(99))) == "unknown");
}

REX_TEST_CASE("A Vulkan device fault report lists its addresses and vendor faults",
              "[gpu][vulkan]") {
  FakeFault fault;
  fault.description = "page fault";
  fault.addresses = {
      {VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT, 0x12345000ull, 0xFFFull},
      {VK_DEVICE_FAULT_ADDRESS_TYPE_INSTRUCTION_POINTER_FAULT_EXT, 0xABCDEF00ull, 0x0ull},
  };
  fault.vendors = {MakeVendor("mmu", 0x2A, 0xDEADBEEFull)};
  // Its binary is not requested.
  fault.vendor_binary_size = 256;

  const std::vector<std::string> lines = Query(fault);
  CHECK(fault.count_calls == 1);
  CHECK(fault.info_calls == 1);
  CHECK_FALSE(fault.binary_requested);
  CHECK_FALSE(fault.wrong_stype);
  REQUIRE(lines.size() == 4);
  CHECK(lines[0] == "VK_EXT_device_fault: \"page fault\", 2 address(es), 1 vendor fault(s)");
  CHECK(lines[1] == "  fault address 0x0000000012345000 (precision 0xFFF) read-invalid");
  CHECK(lines[2] == "  fault address 0x00000000ABCDEF00 (precision 0x0) instruction-pointer-fault");
  CHECK(lines[3] == "  vendor fault code 0x2A data 0x00000000DEADBEEF \"mmu\"");
}

REX_TEST_CASE("A Vulkan device fault without entries logs its description only", "[gpu][vulkan]") {
  FakeFault fault;
  fault.description = "hang";
  const std::vector<std::string> lines = Query(fault);
  REQUIRE(lines.size() == 1);
  CHECK(lines[0] == "VK_EXT_device_fault: \"hang\", 0 address(es), 0 vendor fault(s)");
}

REX_TEST_CASE("A Vulkan device fault keeps the entries counted first when more appear",
              "[gpu][vulkan]") {
  FakeFault fault;
  fault.description = "late";
  fault.addresses = {{VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT, 0x1000ull, 0x0ull}};
  fault.extra_addresses_on_info = 3;
  const std::vector<std::string> lines = Query(fault);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "VK_EXT_device_fault: \"late\", 1 address(es), 0 vendor fault(s)");
  CHECK(lines[1] == "  fault address 0x0000000000001000 (precision 0x0) write-invalid");
}

REX_TEST_CASE("A failed Vulkan device fault query logs why", "[gpu][vulkan]") {
  SECTION("counts") {
    FakeFault fault;
    fault.counts_result = VK_ERROR_OUT_OF_HOST_MEMORY;
    const std::vector<std::string> lines = Query(fault);
    CHECK(fault.info_calls == 0);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "VK_EXT_device_fault: failed to query the fault counts (-1)");
  }
  SECTION("info") {
    FakeFault fault;
    fault.addresses = {{VK_DEVICE_FAULT_ADDRESS_TYPE_NONE_EXT, 0x0ull, 0x0ull}};
    fault.info_result = VK_ERROR_OUT_OF_HOST_MEMORY;
    const std::vector<std::string> lines = Query(fault);
    REQUIRE(lines.size() == 1);
    CHECK(lines[0] == "VK_EXT_device_fault: failed to query the fault info (-1)");
  }
}

REX_TEST_CASE("A Vulkan device fault description without a terminator stays in its array",
              "[gpu][vulkan]") {
  VkDeviceFaultCountsEXT counts = {};
  VkDeviceFaultVendorInfoEXT vendor = {};
  std::memset(vendor.description, 'v', sizeof(vendor.description));
  counts.vendorInfoCount = 1;
  VkDeviceFaultInfoEXT info = {};
  std::memset(info.description, 'd', sizeof(info.description));
  info.pVendorInfos = &vendor;
  const std::vector<std::string> lines = FormatDeviceFaultReport(counts, info);
  REQUIRE(lines.size() == 2);
  CHECK(lines[0] == "VK_EXT_device_fault: \"" + std::string(VK_MAX_DESCRIPTION_SIZE, 'd') +
                        "\", 0 address(es), 1 vendor fault(s)");
  CHECK(lines[1] == "  vendor fault code 0x0 data 0x0000000000000000 \"" +
                        std::string(VK_MAX_DESCRIPTION_SIZE, 'v') + "\"");
}
