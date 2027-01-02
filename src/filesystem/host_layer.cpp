#include "filesystem/host_layer.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <system_error>
#include <vector>

#include <rex/types.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/result.h>
#include <rex/math.h>
#include <rex/memory/virtual_memory.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

namespace rex::filesystem {

namespace {

constexpr u32 kAllocationUnits = 128 * 1024;
constexpr std::string_view kWhiteoutFile = ".rexwhiteouts";
constexpr std::string_view kPartialSuffix = ".rexpart";

bool IsHostName(std::string_view name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find_first_of(":<>\"|?*\\/") == std::string_view::npos &&
         std::ranges::none_of(name, [](char c) { return static_cast<u8>(c) < 0x20; });
}

class HostStream final : public NodeStream {
 public:
  HostStream(Access access, std::unique_ptr<HostFile> file)
      : access_(access), file_(std::move(file)) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    if (!CanRead(access_)) {
      return Err<size_t>(
          BuildError(FileSystemError::kAccessDenied, "the file was opened without read"));
    }
    REX_TRY(const size_t count, file_->Read(offset, buffer));
    if (count == 0 && !buffer.empty()) {
      return Err<size_t>(
          BuildError(FileSystemError::kEndOfFile, "read starts at or past the end of the file"));
    }
    return count;
  }

  [[nodiscard]] Result<size_t> Write(std::span<const u8> buffer, u64 offset) override {
    if (!CanWrite(access_)) {
      return Err<size_t>(
          BuildError(FileSystemError::kAccessDenied, "the file was opened without write"));
    }
    REX_TRY(const size_t count, file_->Write(offset, buffer));
    if (count != 0 && node_) {
      node_->GrowSize(offset + count);
    }
    return count;
  }

  [[nodiscard]] Result<void> SetLength(u64 length) override {
    if (!CanSetLength(access_)) {
      return Err(BuildError(FileSystemError::kAccessDenied, "the file was opened without write"));
    }
    REX_TRY_VOID(file_->SetLength(length));
    if (node_) {
      node_->SetSize(length);
    }
    return Ok();
  }

  [[nodiscard]] Result<void> Flush() override { return CanWrite(access_) ? file_->Flush() : Ok(); }

  [[nodiscard]] Result<std::span<const u8>> GetBytes() override {
    if (!map_) {
      map_ = memory::MappedMemory::Open(file_->GetPath(), memory::MappedMemory::Mode::kRead);
      if (!map_) {
        return Err<std::span<const u8>>(
            BuildError(FileSystemError::kIO,
                       std::format("cannot map '{}'", string::PathToUTF8(file_->GetPath()))));
      }
    }
    return std::span<const u8>(map_->GetData(), map_->GetSize());
  }

 private:
  Access access_;
  std::unique_ptr<HostFile> file_;
  std::unique_ptr<memory::MappedMemory> map_;
};

/** Empties a folder that holds nothing but the leftovers of copies into the write layer. */
void RemovePartialCopies(const std::filesystem::path& folder) {
  std::error_code ec;
  if (std::filesystem::symlink_status(folder, ec).type() != std::filesystem::file_type::directory) {
    return;
  }
  std::vector<std::filesystem::path> partial;
  for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end;
       it.increment(ec)) {
    const std::string name = string::utf8_lower_ascii(string::PathToUTF8(it->path().filename()));
    if (!it->is_regular_file(ec) || !name.ends_with(kPartialSuffix)) {
      return;
    }
    partial.push_back(it->path());
  }
  for (const std::filesystem::path& file : partial) {
    std::filesystem::remove(file, ec);
  }
}

}  // namespace

HostLayer::HostLayer(std::filesystem::path root, bool writable, bool hides_bookkeeping)
    : root_(std::move(root)), writable_(writable), hides_bookkeeping_(hides_bookkeeping) {}

VolumeInfo HostLayer::GetVolume() const {
  return {"STFS", 0, 255, kAllocationUnits, kAllocationUnits, 1, kBytesPerSector};
}

std::filesystem::path HostLayer::HostPath(std::string_view path) const {
  std::filesystem::path result = root_;
  for (std::string_view part : string::utf8_split_path(path)) {
    result /= string::to_path(part);
  }
  return result;
}

bool HostLayer::IsHidden(std::string_view path) const {
  if (!hides_bookkeeping_) {
    return false;
  }
  const std::string name = string::utf8_lower_ascii(string::utf8_find_name_from_guest_path(path));
  if (name.ends_with(kPartialSuffix)) {
    return true;
  }
  return name == kWhiteoutFile && string::utf8_split_path(path).size() == 1;
}

LayerEntry HostLayer::MakeEntry(const HostFileStat& info) const {
  LayerEntry entry;
  entry.info.name = string::PathToUTF8(info.name);
  entry.info.create_time = info.create_time;
  entry.info.access_time = info.access_time;
  entry.info.write_time = info.write_time;
  entry.device = info.device;
  entry.inode = info.inode;
  if (info.directory) {
    entry.info.attributes = FileAttributes::kDirectory;
  } else {
    entry.info.attributes = FileAttributes::kNormal;
    if (!writable_) {
      entry.info.attributes |= FileAttributes::kReadOnly;
    }
    entry.info.size = info.size;
    entry.info.allocation_size = RoundUpNonZero(info.size, u64{kBytesPerSector});
  }
  return entry;
}

Result<LayerEntry> HostLayer::GetEntry(std::string_view path) {
  const std::vector<std::string_view> parts = string::utf8_split_path(path);
  std::optional<HostFileStat> info;
  if (parts.empty()) {
    info = HostStat(root_);
  } else if (IsHostName(parts.back()) && !IsHidden(path)) {
    std::filesystem::path parent = root_;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
      parent /= string::to_path(parts[i]);
    }
    info = HostStat(parent / string::to_path(parts.back()));
    if (!info) {
      info = HostStat(platform::ResolveEntryCase(parent, parts.back()));
    }
  }
  if (!info) {
    return Err<LayerEntry>(
        BuildError(FileSystemError::kNotFound,
                   std::format("'{}' is not in '{}'", path, string::PathToUTF8(root_))));
  }
  return MakeEntry(*info);
}

Result<std::vector<LayerEntry>> HostLayer::List(std::string_view path) {
  std::vector<LayerEntry> result;
  for (const HostFileStat& info : HostList(HostPath(path))) {
    LayerEntry entry = MakeEntry(info);
    if (IsHidden(string::utf8_join_guest_paths(path, entry.info.name))) {
      continue;
    }
    result.push_back(std::move(entry));
  }
  return result;
}

Result<std::unique_ptr<NodeStream>> HostLayer::Open(std::string_view path, Access access) {
  REX_TRY(std::unique_ptr<HostFile> file, HostFile::OpenExisting(HostPath(path), access));
  return std::unique_ptr<NodeStream>(std::make_unique<HostStream>(access, std::move(file)));
}

Result<LayerEntry> HostLayer::Create(std::string_view path, FileAttributes attributes) {
  if (!writable_) {
    return Layer::Create(path, attributes);
  }
  const std::string name(string::utf8_find_name_from_guest_path(path));
  if (!IsHostName(name)) {
    return Err<LayerEntry>(BuildError(FileSystemError::kInvalidPath,
                                      std::format("'{}' is not a valid host name", name)));
  }
  const std::filesystem::path full_path = HostPath(path);
  auto refuse = [&] {
    return Err<LayerEntry>(
        BuildError(FileSystemError::kAccessDenied,
                   std::format("cannot create '{}'", string::PathToUTF8(full_path))));
  };
  if (HasFlags(attributes, FileAttributes::kDirectory)) {
    std::error_code ec;
    if (!std::filesystem::create_directories(full_path, ec)) {
      if (!ec) {
        return Err<LayerEntry>(
            BuildError(FileSystemError::kExists,
                       std::format("'{}' exists on the host", string::PathToUTF8(full_path))));
      }
      return refuse();
    }
  } else {
    REX_TRY_VOID(HostCreateNew(full_path));
  }
  const std::optional<HostFileStat> info = HostStat(full_path);
  if (!info) {
    return refuse();
  }
  return MakeEntry(*info);
}

Result<void> HostLayer::Remove(std::string_view path) {
  if (!writable_) {
    return Layer::Remove(path);
  }
  const std::filesystem::path full_path = HostPath(path);
  auto refuse = [&] {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("cannot delete '{}'", string::PathToUTF8(full_path))));
  };
  std::error_code ec;
  if (std::filesystem::symlink_status(full_path, ec).type() ==
      std::filesystem::file_type::not_found) {
    return Err(BuildError(FileSystemError::kNotFound,
                          std::format("'{}' is not in '{}'", path, string::PathToUTF8(root_))));
  }
  if (hides_bookkeeping_) {
    RemovePartialCopies(full_path);
  }
  if (!std::filesystem::remove(full_path, ec)) {
    if (ec == std::errc::directory_not_empty) {
      return Err(BuildError(FileSystemError::kDirectoryNotEmpty,
                            std::format("'{}' is not empty", string::PathToUTF8(full_path))));
    }
    return refuse();
  }
  if (std::filesystem::status(full_path, ec).type() != std::filesystem::file_type::not_found) {
    return refuse();
  }
  return Ok();
}

Result<void> HostLayer::Move(std::string_view from, std::string_view to, bool replace_existing) {
  if (!writable_) {
    return Layer::Move(from, to, replace_existing);
  }
  const std::string name(string::utf8_find_name_from_guest_path(to));
  if (!IsHostName(name)) {
    return Err(BuildError(FileSystemError::kInvalidPath,
                          std::format("'{}' is not a valid host name", name)));
  }
  return HostMove(HostPath(from), HostPath(to), replace_existing);
}

Result<void> HostLayer::Truncate(std::string_view path) {
  if (!writable_) {
    return Layer::Truncate(path);
  }
  const std::filesystem::path full_path = HostPath(path);
  if (auto file = HostFile::OpenExisting(full_path, Access::kWriteAccess)) {
    return (*file)->SetLength(0);
  }
  std::ofstream stream(full_path, std::ios::binary | std::ios::trunc);
  if (!stream) {
    return Err(BuildError(FileSystemError::kIO,
                          std::format("cannot truncate '{}'", string::PathToUTF8(full_path))));
  }
  return Ok();
}

}  // namespace rex::filesystem
