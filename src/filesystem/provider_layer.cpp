#include "filesystem/provider_layer.h"

#include <format>
#include <optional>

#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/string/path.h>

namespace rex::filesystem {

namespace {

class ProviderStream final : public NodeStream {
 public:
  explicit ProviderStream(std::unique_ptr<IFileReader> reader) : reader_(std::move(reader)) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    if (!reader_) {
      return Err<size_t>(BuildError(FileSystemError::kIsDirectory, "a folder has no bytes"));
    }
    auto count = reader_->Read(buffer, offset);
    if (!count) {
      return Err<size_t>(ToFileSystemError(count.error()));
    }
    if (*count > buffer.size()) {
      return Err<size_t>(BuildError(
          FileSystemError::kIO,
          std::format("a reader returned {} bytes for a buffer of {}", *count, buffer.size())));
    }
    if (*count == 0 && !buffer.empty()) {
      return Err<size_t>(
          BuildError(FileSystemError::kEndOfFile, "read starts at or past the end of the file"));
    }
    return *count;
  }

  [[nodiscard]] std::optional<u64> GetSize() const override {
    return reader_ ? std::optional<u64>(reader_->GetSize()) : std::nullopt;
  }

 private:
  std::unique_ptr<IFileReader> reader_;
};

LayerEntry MakeEntry(const FileStat& stat) {
  LayerEntry entry;
  entry.info.name = stat.name;
  entry.info.create_time = stat.create_time;
  entry.info.access_time = stat.access_time;
  entry.info.write_time = stat.write_time;
  if (HasFlags(stat.attributes, FileAttributes::kDirectory)) {
    entry.info.attributes = FileAttributes::kDirectory;
  } else {
    entry.info.attributes = FileAttributes::kNormal | FileAttributes::kReadOnly;
    entry.info.size = stat.size;
    entry.info.allocation_size = RoundUpNonZero(stat.size, u64{kBytesPerSector});
  }
  return entry;
}

}  // namespace

rex::Error ToFileSystemError(const rex::Error& error) {
  const auto code = static_cast<FileSystemError>(error.code);
  if (code >= FileSystemError::kNotFound && code <= FileSystemError::kNotSameDevice &&
      error.category == BuildError(code, std::string()).category) {
    return error;
  }
  REXFS_WARN("a file system provider returned an error that BuildError did not make, {}",
             error.message);
  return BuildError(FileSystemError::kIO, error.message);
}

ProviderLayer::ProviderLayer(std::shared_ptr<IFileSystemProvider> provider)
    : provider_(std::move(provider)) {}

VolumeStat ProviderLayer::GetVolume() const {
  return {"STFS", 0, 255, 0, 0, 1, kBytesPerSector};
}

Result<LayerEntry> ProviderLayer::Stat(std::string_view path) {
  auto stat = provider_->Stat(path);
  if (!stat) {
    return Err<LayerEntry>(ToFileSystemError(stat.error()));
  }
  LayerEntry entry = MakeEntry(*stat);
  if (entry.info.name.empty() && !path.empty()) {
    entry.info.name = std::string(string::utf8_find_name_from_guest_path(path));
  }
  return entry;
}

Result<std::vector<LayerEntry>> ProviderLayer::List(std::string_view path) {
  auto listed = provider_->List(path);
  if (!listed) {
    return Err<std::vector<LayerEntry>>(ToFileSystemError(listed.error()));
  }
  std::vector<LayerEntry> result;
  result.reserve(listed->size());
  for (const FileStat& stat : *listed) {
    result.push_back(MakeEntry(stat));
  }
  return result;
}

Result<std::unique_ptr<NodeStream>> ProviderLayer::Open(std::string_view path, Access access) {
  (void)access;
  if (path.empty()) {
    return std::unique_ptr<NodeStream>(std::make_unique<ProviderStream>(nullptr));
  }
  REX_TRY(LayerEntry entry, Stat(path));
  if (HasFlags(entry.info.attributes, FileAttributes::kDirectory)) {
    return std::unique_ptr<NodeStream>(std::make_unique<ProviderStream>(nullptr));
  }
  auto reader = provider_->Open(path);
  if (!reader) {
    return Err<std::unique_ptr<NodeStream>>(ToFileSystemError(reader.error()));
  }
  return std::unique_ptr<NodeStream>(std::make_unique<ProviderStream>(std::move(*reader)));
}

}  // namespace rex::filesystem
