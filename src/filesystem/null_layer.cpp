#include "filesystem/null_layer.h"

#include <algorithm>
#include <format>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

namespace rex::filesystem {

namespace {

class NullStream final : public NodeStream {
 public:
  explicit NullStream(Access access) : access_(access) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    (void)buffer;
    (void)offset;
    if (!HasFlags(access_, Access::kReadData)) {
      return Err<size_t>(
          BuildError(FileSystemError::kAccessDenied, "the file was opened without read"));
    }
    return size_t{0};
  }

  [[nodiscard]] Result<size_t> Write(std::span<const u8> buffer, u64 offset) override {
    (void)buffer;
    (void)offset;
    if ((access_ & (Access::kWriteData | Access::kAppendData)) == Access::kNone) {
      return Err<size_t>(
          BuildError(FileSystemError::kAccessDenied, "the file was opened without write"));
    }
    return size_t{0};
  }

  [[nodiscard]] Result<void> SetLength(u64 length) override {
    (void)length;
    if (!HasFlags(access_, Access::kWriteData)) {
      return Err(BuildError(FileSystemError::kAccessDenied, "the file was opened without write"));
    }
    return Ok();
  }

 private:
  Access access_;
};

LayerEntry MakeFile(const std::string& name) {
  LayerEntry entry;
  entry.info.name = name;
  entry.info.attributes = FileAttributes::kNormal;
  return entry;
}

}  // namespace

NullLayer::NullLayer(const std::vector<std::string>& paths, bool writable) : writable_(writable) {
  for (const std::string& path : paths) {
    names_.emplace_back(string::utf8_find_name_from_guest_path(path));
  }
}

VolumeInfo NullLayer::GetVolume() const {
  return {"NullDevice", 0, 40, 0x10, 0x10, 0x80, 0x200};
}

Result<LayerEntry> NullLayer::GetEntry(std::string_view path) {
  const std::string_view name = string::utf8_strip_leading_slashes(path);
  if (name.empty()) {
    LayerEntry root;
    root.info.attributes = FileAttributes::kDirectory;
    return root;
  }
  const auto it = std::ranges::find_if(names_, [&](const std::string& entry) {
    return string::utf8_equal_ignore_case(entry, name);
  });
  if (it == names_.end()) {
    return Err<LayerEntry>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' is not a null path", path)));
  }
  return MakeFile(*it);
}

Result<std::vector<LayerEntry>> NullLayer::List(std::string_view path) {
  std::vector<LayerEntry> result;
  if (string::utf8_strip_leading_slashes(path).empty()) {
    for (const std::string& name : names_) {
      result.push_back(MakeFile(name));
    }
  }
  return result;
}

Result<std::unique_ptr<NodeStream>> NullLayer::Open(std::string_view path, Access access) {
  REX_TRY(LayerEntry entry, GetEntry(path));
  (void)entry;
  return std::unique_ptr<NodeStream>(std::make_unique<NullStream>(access));
}

}  // namespace rex::filesystem
