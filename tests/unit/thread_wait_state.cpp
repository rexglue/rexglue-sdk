/**
 * @file        tests/unit/thread_wait_state.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "thread_wait_state.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <thread>

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include <windows.h>
#include <winternl.h>

#include <vector>
#elif REX_PLATFORM_MAC
#include <mach/mach.h>
#else
#include <linux/futex.h>
#include <sys/syscall.h>

#include <fstream>
#include <string>
#endif

namespace rex::test {

namespace {

#if REX_PLATFORM_WIN32

constexpr ULONG kThreadStateWaiting = 5;
constexpr ULONG kWaitReasonUserRequest = 6;
constexpr LONG kInfoLengthMismatch = static_cast<LONG>(0xC0000004);

using QuerySystemInformationFn = LONG(NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);

#endif

}  // namespace

bool IsThreadWaitingOnObject(u32 system_thread_id) {
#if REX_PLATFORM_WIN32
  static const auto kQuery = reinterpret_cast<QuerySystemInformationFn>(
      GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
  if (!kQuery) {
    return false;
  }
  std::vector<std::byte> buffer(size_t{1} << 20);
  ULONG required = 0;
  LONG status = 0;
  while ((status = kQuery(SystemProcessInformation, buffer.data(),
                          static_cast<ULONG>(buffer.size()), &required)) == kInfoLengthMismatch) {
    buffer.resize(std::max<size_t>(buffer.size() * 2, required));
  }
  if (status < 0) {
    return false;
  }
  const auto process_id = static_cast<ULONG_PTR>(GetCurrentProcessId());
  for (size_t offset = 0;;) {
    const auto* process =
        reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(buffer.data() + offset);
    if (reinterpret_cast<ULONG_PTR>(process->UniqueProcessId) == process_id) {
      const auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(process + 1);
      for (ULONG i = 0; i < process->NumberOfThreads; ++i) {
        if (reinterpret_cast<ULONG_PTR>(threads[i].ClientId.UniqueThread) == system_thread_id) {
          return threads[i].ThreadState == kThreadStateWaiting &&
                 threads[i].WaitReason == kWaitReasonUserRequest;
        }
      }
      return false;
    }
    if (process->NextEntryOffset == 0) {
      return false;
    }
    offset += process->NextEntryOffset;
  }
#elif REX_PLATFORM_MAC
  thread_basic_info_data_t info{};
  mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
  if (thread_info(static_cast<mach_port_t>(system_thread_id), THREAD_BASIC_INFO,
                  reinterpret_cast<thread_info_t>(&info), &count) != KERN_SUCCESS) {
    return false;
  }
  return info.run_state == TH_STATE_WAITING;
#else
  std::ifstream file("/proc/self/task/" + std::to_string(system_thread_id) + "/syscall");
  long number = -1;
  std::string futex_word;
  std::string operation;
  if (!(file >> number >> futex_word >> operation) || number != SYS_futex) {
    return false;
  }
  const unsigned long op = std::stoul(operation, nullptr, 16);
  return (op & FUTEX_CMD_MASK) == FUTEX_WAIT_BITSET;
#endif
}

bool WaitUntilThreadWaitsOnObject(u32 system_thread_id) {
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (!IsThreadWaitingOnObject(system_thread_id)) {
    if (std::chrono::steady_clock::now() >= until) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

}  // namespace rex::test
