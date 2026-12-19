/**
 * @file        tests/unit/base/proc_maps_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "temp_folder.h"

#include <rex/platform.h>

#if REX_PLATFORM_LINUX

#include <filesystem>
#include <fstream>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <rex/memory/virtual_memory.h>

#include "base/proc_map.h"

namespace {

struct Mapping {
  void* address = MAP_FAILED;
  size_t size = 0;

  Mapping(int prot, int fd = -1) : size(static_cast<size_t>(sysconf(_SC_PAGESIZE))) {
    address = mmap(nullptr, size, prot, fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_PRIVATE, fd, 0);
  }
  ~Mapping() {
    if (address != MAP_FAILED) {
      munmap(address, size);
    }
  }
};

rex::memory::PageAccess AccessOf(void* address) {
  size_t length = 0;
  rex::memory::PageAccess access{};
  REQUIRE(rex::memory::QueryProtect(address, length, access));
  CHECK(length > 0);
  return access;
}

}  // namespace

REX_TEST_CASE("QueryProtect reports the protection of read only, read write and no access pages",
              "[base]") {
  const Mapping read_only(PROT_READ);
  const Mapping read_write(PROT_READ | PROT_WRITE);
  const Mapping no_access(PROT_NONE);
  REQUIRE(read_only.address != MAP_FAILED);
  REQUIRE(read_write.address != MAP_FAILED);
  REQUIRE(no_access.address != MAP_FAILED);
  CHECK(AccessOf(read_only.address) == rex::memory::PageAccess::kReadOnly);
  CHECK(AccessOf(read_write.address) == rex::memory::PageAccess::kReadWrite);
  CHECK(AccessOf(no_access.address) == rex::memory::PageAccess::kNoAccess);
}

REX_TEST_CASE(
    "A mapped file with a path longer than the line buffer keeps its fields and the next line",
    "[base]") {
  const rex::test::TempFolder base("rex-proc-maps-");
  std::filesystem::path folder = base.path;
  for (int i = 0; i < 6; ++i) {
    folder /= std::string(200, static_cast<char>('a' + i));
  }
  std::filesystem::create_directories(folder);
  const std::filesystem::path file = folder / "mapped.bin";
  std::ofstream(file, std::ios::binary) << std::string(4096, 'x');
  REQUIRE(file.string().size() > 1024);
  const int fd = open(file.c_str(), O_RDONLY | O_CLOEXEC);
  REQUIRE(fd >= 0);
  const Mapping mapped(PROT_READ, fd);
  close(fd);
  const Mapping after(PROT_READ | PROT_WRITE);
  REQUIRE(mapped.address != MAP_FAILED);
  REQUIRE(after.address != MAP_FAILED);
  // The map holds the path without symbolic links, such as /data/user/0 in an Android app.
  const std::string mapped_path = std::filesystem::canonical(file).string();

  const auto start = reinterpret_cast<rex::u64>(mapped.address);
  bool seen = false;
  rex::memory::ForEachMapping([&](const rex::memory::ProcMapping& mapping) {
    if (mapping.start == start) {
      seen = true;
      CHECK(mapping.end == start + mapped.size);
      CHECK(mapping.perms[0] == 'r');
      CHECK(mapping.perms[1] == '-');
      CHECK(mapping.offset == 0);
      CHECK(mapped_path.starts_with(mapping.path));
      CHECK(mapping.path.size() < mapped_path.size());
    }
    return true;
  });
  CHECK(seen);
  CHECK(AccessOf(mapped.address) == rex::memory::PageAccess::kReadOnly);
  CHECK(AccessOf(after.address) == rex::memory::PageAccess::kReadWrite);
}

#endif
