#include "filesystem/memory_layer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <span>
#include <utility>

#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/math.h>
#include <rex/string/path.h>
#include <rex/string/text.h>

namespace rex::filesystem {

/** The bytes a memory volume may commit, shared by its files. */
struct MemoryBudget {
  u64 capacity = 0;
  std::atomic<u64> used = 0;
};

namespace {

constexpr size_t kChunkSize = 0x10000;
constexpr u32 kComponentNameMaxLength = 42;
constexpr std::array<u8, 4> kFATXMagic = {'X', 'T', 'A', 'F'};
constexpr size_t kFATXHeaderSize = 12;
constexpr size_t kFATXSectorsPerClusterOffset = 8;
constexpr u32 kFATXMaxSectorsPerCluster = 0x800;

u32 ClampToU32(u64 value) {
  return static_cast<u32>(std::min<u64>(value, std::numeric_limits<u32>::max()));
}

std::string_view ParentKey(std::string_view key) {
  const size_t separator = key.find_last_of('\\');
  return separator == std::string_view::npos ? std::string_view() : key.substr(0, separator);
}

bool IsBelow(std::string_view key, std::string_view folder) {
  return key.size() > folder.size() && key.starts_with(folder) && key[folder.size()] == '\\';
}

}  // namespace

class MemoryFile {
 public:
  MemoryFile(std::shared_ptr<MemoryBudget> budget, u64 length, bool fixed_length)
      : budget_(std::move(budget)), length_(length), fixed_length_(fixed_length) {}

  ~MemoryFile() { budget_->used -= chunks_.size() * kChunkSize; }

  MemoryFile(const MemoryFile&) = delete;
  MemoryFile& operator=(const MemoryFile&) = delete;
  MemoryFile(MemoryFile&&) = delete;
  MemoryFile& operator=(MemoryFile&&) = delete;

  [[nodiscard]] u64 GetLength() {
    std::lock_guard lock(mutex_);
    return length_;
  }

  [[nodiscard]] size_t Read(std::span<u8> buffer, u64 offset) {
    std::lock_guard lock(mutex_);
    if (offset >= length_) {
      return 0;
    }
    const size_t count = static_cast<size_t>(std::min<u64>(buffer.size(), length_ - offset));
    for (size_t done = 0; done < count;) {
      const u64 position = offset + done;
      const u64 index = position / kChunkSize;
      const size_t within = static_cast<size_t>(position % kChunkSize);
      const size_t step = std::min(count - done, kChunkSize - within);
      const auto chunk = chunks_.find(index);
      if (chunk == chunks_.end()) {
        std::memset(buffer.data() + done, 0, step);
      } else {
        std::memcpy(buffer.data() + done, chunk->second.get() + within, step);
      }
      done += step;
    }
    return count;
  }

  [[nodiscard]] Result<size_t> Write(std::span<const u8> buffer, u64 offset) {
    if (buffer.empty()) {
      return size_t{0};
    }
    std::lock_guard lock(mutex_);
    if (offset > std::numeric_limits<u64>::max() - buffer.size()) {
      return Err<size_t>(BuildError(FileSystemError::kDiskFull, "the memory volume is full"));
    }
    const u64 end = offset + buffer.size();
    if (fixed_length_ && end > length_) {
      return Err<size_t>(
          BuildError(FileSystemError::kDiskFull, "the write ends past the partition"));
    }
    const u64 first = offset / kChunkSize;
    const u64 last = (end - 1) / kChunkSize;
    u64 missing = 0;
    for (u64 index = first; index <= last; ++index) {
      if (!chunks_.contains(index)) {
        ++missing;
      }
    }
    if (missing) {
      const u64 required = missing * kChunkSize;
      u64 used = budget_->used.load();
      do {
        if (used > budget_->capacity || required > budget_->capacity - used) {
          return Err<size_t>(BuildError(FileSystemError::kDiskFull, "the memory volume is full"));
        }
      } while (!budget_->used.compare_exchange_weak(used, used + required));
      for (u64 index = first; index <= last; ++index) {
        if (!chunks_.contains(index)) {
          chunks_.emplace(index, std::make_unique<u8[]>(kChunkSize));
        }
      }
    }
    for (size_t done = 0; done < buffer.size();) {
      const u64 position = offset + done;
      const size_t within = static_cast<size_t>(position % kChunkSize);
      const size_t step = std::min(buffer.size() - done, kChunkSize - within);
      std::memcpy(chunks_[position / kChunkSize].get() + within, buffer.data() + done, step);
      done += step;
    }
    length_ = std::max(length_, end);
    return buffer.size();
  }

  [[nodiscard]] Result<void> SetLength(u64 length) {
    if (fixed_length_) {
      return Err(BuildError(FileSystemError::kUnsupported, "the partition has a fixed size"));
    }
    std::lock_guard lock(mutex_);
    if (length < length_) {
      const u64 kept = (length + kChunkSize - 1) / kChunkSize;
      const auto first_freed = chunks_.lower_bound(kept);
      const u64 freed = static_cast<u64>(std::distance(first_freed, chunks_.end()));
      chunks_.erase(first_freed, chunks_.end());
      budget_->used -= freed * kChunkSize;
      const size_t within = static_cast<size_t>(length % kChunkSize);
      if (within) {
        if (const auto chunk = chunks_.find(length / kChunkSize); chunk != chunks_.end()) {
          std::memset(chunk->second.get() + within, 0, kChunkSize - within);
        }
      }
    }
    length_ = length;
    return Ok();
  }

 private:
  std::shared_ptr<MemoryBudget> budget_;
  std::mutex mutex_;
  u64 length_;
  bool fixed_length_;
  /** Keyed by chunk index. A missing chunk reads as zero. */
  std::map<u64, std::unique_ptr<u8[]>> chunks_;
};

namespace {

class MemoryStream final : public NodeStream {
 public:
  MemoryStream(Access access, std::shared_ptr<MemoryFile> file, bool tracks_node)
      : access_(access), file_(std::move(file)), tracks_node_(tracks_node) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    if (!CanRead(access_)) {
      return Err<size_t>(
          BuildError(FileSystemError::kAccessDenied, "the file was opened without read"));
    }
    const size_t count = file_->Read(buffer, offset);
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
    REX_TRY(const size_t count, file_->Write(buffer, offset));
    if (count > 0 && tracks_node_ && node_) {
      node_->GrowSize(offset + count);
    }
    return count;
  }

  [[nodiscard]] Result<void> SetLength(u64 length) override {
    if (!CanSetLength(access_)) {
      return Err(BuildError(FileSystemError::kAccessDenied, "the file was opened without write"));
    }
    REX_TRY_VOID(file_->SetLength(length));
    if (tracks_node_ && node_) {
      node_->SetSize(length);
    }
    return Ok();
  }

 private:
  Access access_;
  std::shared_ptr<MemoryFile> file_;
  bool tracks_node_;
};

Result<std::unique_ptr<NodeStream>> MakeStream(Access access, std::shared_ptr<MemoryFile> file,
                                               bool tracks_node) {
  return std::unique_ptr<NodeStream>(
      std::make_unique<MemoryStream>(access, std::move(file), tracks_node));
}

}  // namespace

MemoryLayer::MemoryLayer(const MemoryLayerOptions& options)
    : options_(options), budget_(std::make_shared<MemoryBudget>()) {
  budget_->capacity = options.capacity;
  if (options.raw_root) {
    raw_ = std::make_shared<MemoryFile>(budget_, options.capacity, true);
  }
}

MemoryLayer::~MemoryLayer() = default;

std::string MemoryLayer::Key(std::string_view path) {
  return string::utf8_lower_ascii(string::utf8_strip_leading_slashes(path));
}

LayerEntry MemoryLayer::MakeEntry(const Entry& entry) const {
  LayerEntry result;
  result.info.name = entry.name;
  if (!entry.file) {
    result.info.attributes = FileAttributes::kDirectory;
    return result;
  }
  result.info.attributes = FileAttributes::kNormal;
  result.info.size = entry.file->GetLength();
  result.info.allocation_size = RoundUpNonZero(result.info.size, u64{kBytesPerSector});
  return result;
}

void MemoryLayer::AddFile(std::string_view name, u64 length) {
  std::lock_guard lock(mutex_);
  entries_.insert_or_assign(Key(name), Entry{std::string(string::utf8_strip_leading_slashes(name)),
                                             std::make_shared<MemoryFile>(budget_, length, false)});
}

VolumeInfo MemoryLayer::GetVolume() const {
  u64 unit = options_.cluster_size;
  if (raw_) {
    std::array<u8, kFATXHeaderSize> header{};
    if (raw_->Read(header, 0) == header.size() &&
        std::equal(kFATXMagic.begin(), kFATXMagic.end(), header.begin())) {
      be_u32 sectors;
      std::memcpy(&sectors, header.data() + kFATXSectorsPerClusterOffset, sizeof(sectors));
      const u32 count = sectors;
      if (count >= 1 && count <= kFATXMaxSectorsPerCluster) {
        unit = u64{count} * kBytesPerSector;
      }
    }
  }
  const u64 capacity = options_.capacity;
  const u64 used = std::min(budget_->used.load(), capacity);
  return {"FATX",
          0,
          kComponentNameMaxLength,
          ClampToU32(capacity / unit),
          ClampToU32((capacity - used) / unit),
          ClampToU32(unit / kBytesPerSector),
          kBytesPerSector};
}

Result<LayerEntry> MemoryLayer::GetEntry(std::string_view path) {
  const std::string key = Key(path);
  if (key.empty()) {
    LayerEntry root;
    root.info.attributes = FileAttributes::kDirectory;
    return root;
  }
  std::lock_guard lock(mutex_);
  const auto it = entries_.find(key);
  if (it == entries_.end()) {
    return Err<LayerEntry>(BuildError(FileSystemError::kNotFound,
                                      std::format("'{}' is not on the memory volume", path)));
  }
  return MakeEntry(it->second);
}

Result<std::vector<LayerEntry>> MemoryLayer::List(std::string_view path) {
  const std::string key = Key(path);
  std::lock_guard lock(mutex_);
  if (!key.empty()) {
    const auto folder = entries_.find(key);
    if (folder == entries_.end() || folder->second.file) {
      return Err<std::vector<LayerEntry>>(
          BuildError(FileSystemError::kNotFound,
                     std::format("'{}' is not a folder on the memory volume", path)));
    }
  }
  std::vector<LayerEntry> result;
  for (const auto& [child, entry] : entries_) {
    const bool direct =
        key.empty() ? child.find('\\') == std::string::npos
                    : IsBelow(child, key) && child.find('\\', key.size() + 1) == std::string::npos;
    if (direct) {
      result.push_back(MakeEntry(entry));
    }
  }
  return result;
}

Result<std::unique_ptr<NodeStream>> MemoryLayer::Open(std::string_view path, Access access) {
  const std::string key = Key(path);
  if (key.empty()) {
    if (raw_) {
      return MakeStream(access, raw_, false);
    }
    return MakeStream(access, std::make_shared<MemoryFile>(budget_, 0, true), false);
  }
  std::shared_ptr<MemoryFile> file;
  {
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
      return Err<std::unique_ptr<NodeStream>>(BuildError(
          FileSystemError::kNotFound, std::format("'{}' is not on the memory volume", path)));
    }
    file = it->second.file;
  }
  if (!file) {
    return MakeStream(access, std::make_shared<MemoryFile>(budget_, 0, true), false);
  }
  return MakeStream(access, std::move(file), true);
}

Result<LayerEntry> MemoryLayer::Create(std::string_view path, FileAttributes attributes) {
  const std::string_view relative = string::utf8_strip_leading_slashes(path);
  const std::string key = Key(relative);
  const std::string name = string::utf8_find_name_from_guest_path(relative);
  if (!IsSafeName(name)) {
    return Err<LayerEntry>(
        BuildError(FileSystemError::kInvalidPath, std::format("'{}' is not a valid name", path)));
  }
  std::lock_guard lock(mutex_);
  if (entries_.contains(key)) {
    return Err<LayerEntry>(BuildError(FileSystemError::kExists, std::format("'{}' exists", path)));
  }
  const std::string parent(ParentKey(key));
  if (HasFlags(attributes, FileAttributes::kDirectory)) {
    for (size_t end = relative.find('\\'); end != std::string_view::npos;
         end = relative.find('\\', end + 1)) {
      const std::string folder = string::utf8_lower_ascii(relative.substr(0, end));
      const auto found = entries_.find(folder);
      if (found == entries_.end()) {
        entries_.emplace(
            folder,
            Entry{string::utf8_find_name_from_guest_path(relative.substr(0, end)), nullptr});
      } else if (found->second.file) {
        return Err<LayerEntry>(BuildError(FileSystemError::kPathNotFound,
                                          std::format("a folder of '{}' is a file", path)));
      }
    }
    const auto inserted = entries_.emplace(key, Entry{name, nullptr}).first;
    return MakeEntry(inserted->second);
  }
  if (!parent.empty()) {
    const auto found = entries_.find(parent);
    if (found == entries_.end() || found->second.file) {
      return Err<LayerEntry>(BuildError(FileSystemError::kPathNotFound,
                                        std::format("the folder of '{}' does not exist", path)));
    }
  }
  const auto inserted =
      entries_.emplace(key, Entry{name, std::make_shared<MemoryFile>(budget_, 0, false)}).first;
  return MakeEntry(inserted->second);
}

Result<void> MemoryLayer::Remove(std::string_view path) {
  const std::string key = Key(path);
  std::lock_guard lock(mutex_);
  const auto it = entries_.find(key);
  if (it == entries_.end()) {
    return Err(BuildError(FileSystemError::kNotFound,
                          std::format("'{}' is not on the memory volume", path)));
  }
  if (!it->second.file &&
      std::ranges::any_of(entries_, [&](const auto& item) { return IsBelow(item.first, key); })) {
    return Err(
        BuildError(FileSystemError::kDirectoryNotEmpty, std::format("'{}' is not empty", path)));
  }
  entries_.erase(it);
  return Ok();
}

Result<void> MemoryLayer::Move(std::string_view from, std::string_view to, bool replace_existing) {
  const std::string from_key = Key(from);
  const std::string_view to_relative = string::utf8_strip_leading_slashes(to);
  const std::string to_key = Key(to_relative);
  const std::string name = string::utf8_find_name_from_guest_path(to_relative);
  std::lock_guard lock(mutex_);
  const auto source = entries_.find(from_key);
  if (source == entries_.end()) {
    return Err(BuildError(FileSystemError::kNotFound,
                          std::format("'{}' is not on the memory volume", from)));
  }
  if (!IsSafeName(name)) {
    return Err(
        BuildError(FileSystemError::kInvalidPath, std::format("'{}' is not a valid name", to)));
  }
  if (IsBelow(to_key, from_key)) {
    return Err(
        BuildError(FileSystemError::kInvalidPath, std::format("'{}' is below '{}'", to, from)));
  }
  const std::string parent(ParentKey(to_key));
  if (!parent.empty()) {
    const auto found = entries_.find(parent);
    if (found == entries_.end() || found->second.file) {
      return Err(BuildError(FileSystemError::kPathNotFound,
                            std::format("the folder of '{}' does not exist", to)));
    }
  }
  if (to_key == from_key) {
    source->second.name = name;
    return Ok();
  }
  if (const auto target = entries_.find(to_key); target != entries_.end()) {
    if (!replace_existing) {
      return Err(BuildError(FileSystemError::kExists, std::format("'{}' exists", to)));
    }
    if (!target->second.file) {
      return Err(BuildError(FileSystemError::kAccessDenied, std::format("'{}' is a folder", to)));
    }
    entries_.erase(target);
  }
  std::vector<std::pair<std::string, Entry>> moved;
  for (auto it = entries_.begin(); it != entries_.end();) {
    if (it->first == from_key || IsBelow(it->first, from_key)) {
      moved.emplace_back(to_key + it->first.substr(from_key.size()), std::move(it->second));
      it = entries_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& [key, entry] : moved) {
    if (key == to_key) {
      entry.name = name;
    }
    entries_.insert_or_assign(std::move(key), std::move(entry));
  }
  return Ok();
}

Result<void> MemoryLayer::Truncate(std::string_view path) {
  std::shared_ptr<MemoryFile> file;
  {
    const std::string key = Key(path);
    std::lock_guard lock(mutex_);
    const auto it = entries_.find(key);
    if (it == entries_.end()) {
      return Err(BuildError(FileSystemError::kNotFound,
                            std::format("'{}' is not on the memory volume", path)));
    }
    if (!it->second.file) {
      return Err(BuildError(FileSystemError::kIsDirectory, std::format("'{}' is a folder", path)));
    }
    file = it->second.file;
  }
  return file->SetLength(0);
}

}  // namespace rex::filesystem
