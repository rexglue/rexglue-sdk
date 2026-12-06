#include "filesystem/provider.h"

#include <algorithm>
#include <array>
#include <format>
#include <limits>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/string/path.h>
#include <rex/string/text.h>

#include "filesystem/container.h"
#include "filesystem/container_layer.h"
#include "filesystem/host_layer.h"
#include "filesystem/memory_layer.h"
#include "filesystem/null_layer.h"
#include "filesystem/provider_layer.h"

namespace rex::filesystem {

namespace {

constexpr u32 kMaxDepth = 128;
constexpr std::string_view kWhiteoutFile = ".rexwhiteouts";
constexpr std::string_view kPartialSuffix = ".rexpart";

bool TypeMatches(ProviderType type, ContainerType found) {
  if (type == ProviderType::kDiscImage) {
    return found == ContainerType::kGDFX;
  }
  return found == ContainerType::kSTFS || found == ContainerType::kSVOD;
}

Result<std::unique_ptr<Layer>> MakeProviderLayer(std::shared_ptr<IFileSystemProvider> provider,
                                                 std::string_view name) {
  if (!provider) {
    return Err<std::unique_ptr<Layer>>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' names no file provider", name)));
  }
  auto root = provider->Stat({});
  if (!root) {
    return Err<std::unique_ptr<Layer>>(ToFileSystemError(root.error()));
  }
  if (!HasFlags(root->attributes, FileAttributes::kDirectory)) {
    return Err<std::unique_ptr<Layer>>(BuildError(
        FileSystemError::kNotDirectory,
        std::format("the file provider of '{}' does not serve a folder as its root", name)));
  }
  return std::unique_ptr<Layer>(std::make_unique<ProviderLayer>(std::move(provider)));
}

Result<std::unique_ptr<Layer>> MakeSourceLayer(const MountSource& source) {
  if (source.provider) {
    return MakeProviderLayer(source.provider, "VFS overlay");
  }
  std::error_code ec;
  const std::filesystem::path path = std::filesystem::absolute(source.path, ec);
  const std::filesystem::file_status status = std::filesystem::status(path, ec);
  if (!std::filesystem::exists(status)) {
    return Err<std::unique_ptr<Layer>>(BuildError(
        FileSystemError::kNotFound,
        std::format("VFS overlay '{}' does not exist", string::PathToUTF8(source.path))));
  }
  if (std::filesystem::is_directory(status)) {
    return std::unique_ptr<Layer>(std::make_unique<HostLayer>(path, false, false));
  }
  auto opened = Container::Open(path);
  if (!opened) {
    return Err<std::unique_ptr<Layer>>(
        BuildError(CodeOf(opened.error()),
                   std::format("VFS overlay '{}' cannot be mounted, {}",
                               string::PathToUTF8(source.path), opened.error().message)));
  }
  return std::unique_ptr<Layer>(std::make_unique<ContainerLayer>(*std::move(opened)));
}

template <typename Visit>
void ForEachNode(Node& node, const Visit& visit) {
  visit(node);
  for (const std::unique_ptr<Node>& child : node.GetChildren()) {
    ForEachNode(*child, visit);
  }
}

}  // namespace

Provider::Provider(Key, MountEntry entry) : entry_(std::move(entry)) {}

Provider::~Provider() {
  detached_.clear();
  root_.reset();
  layers_.clear();
  if (discard_writes_) {
    std::error_code ec;
    std::filesystem::remove_all(write_root_, ec);
  }
}

Result<std::unique_ptr<Provider>> Provider::Create(const MountEntry& entry,
                                                   const std::filesystem::path& scratch_root) {
  auto provider = std::make_unique<Provider>(Key{}, entry);
  MountEntry& mount = provider->entry_;
  switch (entry.type) {
    case ProviderType::kHostDirectory: {
      const bool writable = HasFlags(entry.flags, MountFlags::kWritable);
      std::error_code ec;
      if (!std::filesystem::exists(entry.source, ec)) {
        if (!writable) {
          return Err<std::unique_ptr<Provider>>(BuildError(
              FileSystemError::kNotFound,
              std::format("host folder '{}' does not exist", string::PathToUTF8(entry.source))));
        }
        std::filesystem::create_directories(entry.source, ec);
      }
      provider->layers_.push_back(std::make_unique<HostLayer>(entry.source, writable, false));
      provider->write_layer_ = writable ? 0 : kNoLayer;
      break;
    }
    case ProviderType::kSTFS:
    case ProviderType::kDiscImage: {
      REX_TRY(Container container, Container::Open(entry.source));
      if (!TypeMatches(entry.type, container.GetType())) {
        return Err<std::unique_ptr<Provider>>(
            BuildError(FileSystemError::kCorrupt,
                       std::format("'{}' does not hold the container type mount '{}' names",
                                   string::PathToUTF8(entry.source), entry.path)));
      }
      mount.flags &= ~MountFlags::kWritable;
      if (container.GetType() == ContainerType::kSTFS) {
        mount.flags |= MountFlags::kSTFS;
      } else {
        mount.flags &= ~MountFlags::kSTFS;
      }
      provider->layers_.push_back(std::make_unique<ContainerLayer>(std::move(container)));
      break;
    }
    case ProviderType::kProvider: {
      REX_TRY(std::unique_ptr<Layer> layer, MakeProviderLayer(entry.provider, entry.path));
      mount.flags &= ~MountFlags::kWritable;
      provider->layers_.push_back(std::move(layer));
      break;
    }
    case ProviderType::kNull: {
      const bool writable = HasFlags(entry.flags, MountFlags::kWritable);
      provider->layers_.push_back(std::make_unique<NullLayer>(entry.null_paths, writable));
      provider->write_layer_ = writable ? 0 : kNoLayer;
      break;
    }
    case ProviderType::kMemory: {
      const bool writable = HasFlags(entry.flags, MountFlags::kWritable);
      provider->layers_.push_back(std::make_unique<MemoryLayer>(MemoryLayerOptions{}));
      provider->write_layer_ = writable ? 0 : kNoLayer;
      break;
    }
  }
  if (provider->layers_.empty()) {
    return Err<std::unique_ptr<Provider>>(BuildError(
        FileSystemError::kUnsupported, std::format("mount '{}' names provider type {}", entry.path,
                                                   std::to_underlying(entry.type))));
  }
  if (!entry.vfs_overlays.empty()) {
    std::vector<std::unique_ptr<Layer>> overlays;
    for (const MountSource& source : entry.vfs_overlays) {
      REX_TRY(std::unique_ptr<Layer> layer, MakeSourceLayer(source));
      overlays.push_back(std::move(layer));
    }
    provider->layers_.insert(provider->layers_.begin(), std::make_move_iterator(overlays.begin()),
                             std::make_move_iterator(overlays.end()));
    if (provider->write_layer_ != kNoLayer) {
      provider->write_layer_ = static_cast<u32>(provider->layers_.size() - 1);
    }
  }
  const bool read_only_base = entry.type == ProviderType::kSTFS ||
                              entry.type == ProviderType::kDiscImage ||
                              entry.type == ProviderType::kProvider;
  if (read_only_base && !entry.vfs_write_overlay.empty()) {
    REX_TRY_VOID(provider->AddWriteFolder(entry.vfs_write_overlay, false));
  } else if (read_only_base && !scratch_root.empty()) {
    REX_TRY_VOID(provider->AddWriteFolder(scratch_root, true));
  } else if (!entry.vfs_write_overlay.empty()) {
    REXFS_WARN("the VFS write overlay of '{}' is ignored for a folder, null or memory source",
               entry.path);
  }
  REX_TRY_VOID(provider->Build());
  return provider;
}

Result<std::unique_ptr<Provider>> Provider::CreateWithLayer(const MountEntry& entry,
                                                            std::unique_ptr<Layer> base) {
  auto provider = std::make_unique<Provider>(Key{}, entry);
  const bool writable = base->IsWritable() && HasFlags(entry.flags, MountFlags::kWritable);
  provider->layers_.push_back(std::move(base));
  provider->write_layer_ = writable ? 0 : kNoLayer;
  REX_TRY_VOID(provider->Build());
  return provider;
}

Result<void> Provider::Build() {
  std::vector<Backing> backings;
  backings.reserve(layers_.size());
  for (u32 index = 0; index < layers_.size(); ++index) {
    backings.push_back({index, std::string()});
  }
  FileStat info;
  HostIDs ancestors;
  if (const auto root = layers_.back()->Stat(std::string())) {
    info = root->info;
    if (root->inode) {
      ancestors.emplace_back(root->device, root->inode);
    }
  }
  info.name.clear();
  info.attributes |= FileAttributes::kDirectory;
  root_ = std::make_unique<Node>(*this, nullptr, std::string(), info, std::move(backings));
  return BuildChildren(*root_, ancestors, 0);
}

Result<void> Provider::BuildChildren(Node& folder, HostIDs& ancestors, u32 depth, u32 only_layer) {
  if (depth > kMaxDepth) {
    return Err(BuildError(
        FileSystemError::kInvalidPath,
        std::format("'{}' is nested deeper than {} levels", folder.GetAbsolutePath(), kMaxDepth)));
  }
  std::unordered_map<Node*, HostIDs> folders;
  const std::vector<Backing> backings = folder.backings_;
  for (const Backing& backing : backings) {
    if (only_layer != kNoLayer && backing.layer != only_layer) {
      continue;
    }
    auto listed = layers_[backing.layer]->List(backing.path);
    if (!listed) {
      REXFS_WARN("cannot list '{}', {}", folder.GetAbsolutePath(), listed.error().message);
      continue;
    }
    std::unordered_set<std::string> seen;
    for (LayerEntry& entry : *listed) {
      const std::string& name = entry.info.name;
      const std::string child_path = string::utf8_join_guest_paths(folder.GetPath(), name);
      if (!IsSafeName(name) || !seen.insert(string::utf8_lower_ascii(name)).second) {
        REXFS_WARN("'{}' is skipped, its name is empty, unsafe or listed twice", child_path);
        continue;
      }
      const bool is_directory = HasFlags(entry.info.attributes, FileAttributes::kDirectory);
      Node* child = folder.GetChild(name);
      if (backing.layer != write_layer_ && IsWhiteout(child_path)) {
        continue;
      }
      const Backing found{backing.layer, string::utf8_join_guest_paths(backing.path, name)};
      if (!child) {
        child = folder.AddChild(std::make_unique<Node>(*this, &folder, child_path, entry.info,
                                                       std::vector<Backing>{found}));
      } else if (child->IsDirectory() == is_directory) {
        if (only_layer == kNoLayer) {
          child->backings_.push_back(found);
        } else {
          const auto position = std::ranges::find_if(
              child->backings_, [&](const Backing& held) { return held.layer > found.layer; });
          const bool top = position == child->backings_.begin();
          child->backings_.insert(position, found);
          if (top && !is_directory) {
            child->info_.attributes = entry.info.attributes;
            child->info_.size = entry.info.size;
            child->info_.allocation_size = entry.info.allocation_size;
            child->info_.create_time = entry.info.create_time;
            child->info_.access_time = entry.info.access_time;
            child->info_.write_time = entry.info.write_time;
          }
        }
      } else {
        REXFS_WARN("'{}' is a file in one layer and a folder in another, the first one wins",
                   child_path);
        continue;
      }
      if (is_directory && entry.inode) {
        folders[child].emplace_back(entry.device, entry.inode);
      } else if (is_directory) {
        folders[child];
      }
    }
  }
  for (const std::unique_ptr<Node>& child : folder.GetChildren()) {
    const auto it = folders.find(child.get());
    if (it == folders.end()) {
      continue;
    }
    const bool cycle = std::ranges::any_of(it->second, [&](const auto& id) {
      return std::ranges::find(ancestors, id) != ancestors.end();
    });
    if (cycle) {
      continue;
    }
    const size_t mark = ancestors.size();
    ancestors.insert(ancestors.end(), it->second.begin(), it->second.end());
    const auto built = BuildChildren(*child, ancestors, depth + 1, only_layer);
    ancestors.resize(mark);
    if (!built) {
      return built;
    }
  }
  return Ok();
}

Result<void> Provider::AddVFSOverlay(MountSource source) {
  std::lock_guard lock(mutex_);
  REX_TRY(std::unique_ptr<Layer> layer, MakeSourceLayer(source));
  const u32 index = first_overlay_;
  ForEachNode(*root_, [&](Node& node) {
    for (Backing& backing : node.backings_) {
      if (backing.layer >= index) {
        ++backing.layer;
      }
    }
  });
  if (write_layer_ != kNoLayer && write_layer_ >= index) {
    ++write_layer_;
  }
  layers_.insert(layers_.begin() + index, std::move(layer));
  entry_.vfs_overlays.insert(entry_.vfs_overlays.begin(), std::move(source));
  root_->backings_.insert(root_->backings_.begin() + index, Backing{index, std::string()});
  HostIDs ancestors;
  return BuildChildren(*root_, ancestors, 0, index);
}

Result<void> Provider::RemoveVFSOverlay(const MountSource& source) {
  std::lock_guard lock(mutex_);
  const auto found = std::ranges::find_if(entry_.vfs_overlays, [&](const MountSource& overlay) {
    return source.provider ? overlay.provider == source.provider
                           : !overlay.provider && overlay.path == source.path;
  });
  if (found == entry_.vfs_overlays.end()) {
    return Err(BuildError(
        FileSystemError::kNotFound,
        std::format("no VFS overlay '{}' on '{}'",
                    source.provider ? std::string("provider") : string::PathToUTF8(source.path),
                    entry_.path)));
  }
  const u32 index = first_overlay_ + static_cast<u32>(found - entry_.vfs_overlays.begin());
  Retire(*root_, index);
  if (write_layer_ != kNoLayer && write_layer_ > index) {
    --write_layer_;
  }
  entry_.vfs_overlays.erase(found);
  layers_.erase(layers_.begin() + index);
  return Ok();
}

void Provider::Retire(Node& node, u32 removed) {
  std::vector<Node*> gone;
  for (const std::unique_ptr<Node>& child : node.children_) {
    Retire(*child, removed);
    if (child->backings_.empty()) {
      gone.push_back(child.get());
    }
  }
  for (Node* child : gone) {
    node.RemoveChild(*child);
  }
  bool top_changed = false;
  for (size_t index = 0; index < node.backings_.size();) {
    Backing& backing = node.backings_[index];
    if (backing.layer == removed) {
      top_changed = top_changed || index == 0;
      node.backings_.erase(node.backings_.begin() + static_cast<std::ptrdiff_t>(index));
      continue;
    }
    if (backing.layer > removed) {
      --backing.layer;
    }
    ++index;
  }
  if (top_changed && !node.backings_.empty() && !node.IsDirectory()) {
    const Backing& top = node.backings_.front();
    if (const auto entry =
            layers_[top.layer < removed ? top.layer : top.layer + 1]->Stat(top.path)) {
      node.info_.attributes = entry->info.attributes;
      node.info_.size = entry->info.size;
      node.info_.allocation_size = entry->info.allocation_size;
      node.info_.create_time = entry->info.create_time;
      node.info_.access_time = entry->info.access_time;
      node.info_.write_time = entry->info.write_time;
    }
  }
}

VolumeStat Provider::GetVolume() const {
  VolumeStat volume = layers_.back()->GetVolume();
  if (write_root_.empty()) {
    return volume;
  }
  std::error_code ec;
  const u64 unit = u64{volume.sectors_per_allocation_unit} * volume.bytes_per_sector;
  const u64 free = unit ? std::filesystem::space(write_root_, ec).available / unit : 0;
  constexpr u64 kMax = std::numeric_limits<u32>::max();
  volume.available_allocation_units = static_cast<u32>(std::min(free, kMax));
  volume.total_allocation_units =
      static_cast<u32>(std::min(u64{volume.total_allocation_units} + free, kMax));
  return volume;
}

Node* Provider::Resolve(std::string_view path) {
  if (Node* resolved = root_->ResolvePath(path)) {
    return resolved;
  }
  std::lock_guard lock(mutex_);
  Node* current = root_.get();
  for (std::string_view part : string::utf8_split_path(path)) {
    if (part.empty()) {
      continue;
    }
    if (Node* child = current->GetChild(part)) {
      current = child;
      continue;
    }
    if (!current->IsDirectory()) {
      return nullptr;
    }
    current = LookupMissing(*current, part);
    if (!current) {
      return nullptr;
    }
  }
  return current;
}

Node* Provider::LookupMissing(Node& folder, std::string_view name) {
  const std::array<u32, 2> candidates{write_layer_, static_cast<u32>(layers_.size() - 1)};
  for (size_t i = 0; i < candidates.size(); ++i) {
    const u32 index = candidates[i];
    if (index == kNoLayer || (i == 1 && index == candidates[0])) {
      continue;
    }
    Layer& layer = *layers_[index];
    const Backing* backing = folder.FindBacking(index);
    if (!layer.CanChange() || !backing) {
      continue;
    }
    if (index != write_layer_ &&
        IsWhiteout(string::utf8_join_guest_paths(folder.GetPath(), name))) {
      continue;
    }
    const auto entry = layer.Stat(string::utf8_join_guest_paths(backing->path, name));
    if (!entry) {
      continue;
    }
    Node* child = folder.AddChild(std::make_unique<Node>(
        *this, &folder, string::utf8_join_guest_paths(folder.GetPath(), entry->info.name),
        entry->info,
        std::vector<Backing>{
            {index, string::utf8_join_guest_paths(backing->path, entry->info.name)}}));
    if (child->IsDirectory()) {
      HostIDs ancestors;
      if (entry->inode) {
        ancestors.emplace_back(entry->device, entry->inode);
      }
      if (auto built = BuildChildren(*child, ancestors, 0); !built) {
        REXFS_WARN("'{}' is read in part, {}", child->GetAbsolutePath(), built.error().message);
      }
    }
    return child;
  }
  return nullptr;
}

void Provider::AddWhiteout(std::string_view path) {
  std::lock_guard lock(mutex_);
  if (whiteouts_.insert(string::utf8_lower_ascii(path)).second && persist_whiteouts_) {
    SaveWhiteouts();
  }
}

void Provider::SaveWhiteouts() {
  std::vector<std::string> lines(whiteouts_.begin(), whiteouts_.end());
  std::ranges::sort(lines);
  std::string text;
  for (const std::string& line : lines) {
    text += line;
    text += '\n';
  }
  if (auto written = platform::WriteHostFile(write_root_ / kWhiteoutFile, text); !written) {
    REXFS_WARN("cannot save the deleted paths of '{}', {}", entry_.path, written.error().message);
  }
}

Result<void> Provider::AddWriteFolder(const std::filesystem::path& folder, bool scratch) {
  std::error_code ec;
  std::filesystem::path root = std::filesystem::absolute(folder, ec);
  if (scratch) {
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    if (!std::filesystem::is_directory(root, ec)) {
      REXFS_WARN("the scratch folder '{}' cannot be made, writes to '{}' are refused",
                 string::PathToUTF8(root), entry_.path);
      return Ok();
    }
    discard_writes_ = true;
  } else {
    if (!std::filesystem::is_directory(root, ec)) {
      if (!std::filesystem::is_directory(root.parent_path(), ec)) {
        return Err(BuildError(FileSystemError::kNotFound,
                              std::format("the parent of VFS write overlay '{}' does not exist",
                                          string::PathToUTF8(folder))));
      }
      if (!std::filesystem::create_directory(root, ec)) {
        return Err(BuildError(
            FileSystemError::kAccessDenied,
            std::format("VFS write overlay '{}' cannot be made", string::PathToUTF8(folder))));
      }
    }
    for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (it->is_regular_file(ec) &&
          string::utf8_lower_ascii(string::PathToUTF8(it->path().filename()))
              .ends_with(kPartialSuffix)) {
        std::filesystem::remove(it->path(), ec);
      }
    }
    persist_whiteouts_ = true;
    if (auto saved = platform::ReadHostFile(root / kWhiteoutFile)) {
      const std::string text(saved->begin(), saved->end());
      for (std::string_view line : string::utf8_split(text, "\n", true)) {
        while (line.ends_with('\r')) {
          line.remove_suffix(1);
        }
        if (!line.empty()) {
          whiteouts_.insert(string::utf8_lower_ascii(line));
        }
      }
    }
  }
  write_root_ = root;
  layers_.insert(layers_.begin(), std::make_unique<HostLayer>(root, true, true));
  write_layer_ = 0;
  first_overlay_ = 1;
  return Ok();
}

Result<void> Provider::CopyUp(Node& node) {
  return CopyUpNode(node, true);
}

Result<void> Provider::CopyUpNode(Node& node, bool may_wait) {
  constexpr size_t kChunk = 1 << 20;
  Backing source;
  std::string guest_path;
  u64 size = 0;
  auto holds_copy = [&] {
    std::lock_guard lock(mutex_);
    source = node.backings_.front();
    size = node.info_.size;
    guest_path = node.info_.absolute_path;
    return write_layer_ == kNoLayer ? false : source.layer == write_layer_;
  };
  if (write_layer_ == kNoLayer) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is on a read only mount", node.info_.absolute_path)));
  }
  if (holds_copy()) {
    return Ok();
  }
  std::unique_lock copy_lock(copy_mutex_, std::defer_lock);
  if (may_wait) {
    copy_lock.lock();
  } else if (!copy_lock.try_lock()) {
    return Err(BuildError(FileSystemError::kSharingViolation,
                          std::format("another copy runs on '{}'", entry_.path)));
  }
  if (holds_copy()) {
    return Ok();
  }
  std::string final_path;
  {
    std::lock_guard lock(mutex_);
    REX_TRY(Backing parent_backing, node.parent_->EnsureWriteBacking());
    final_path = string::utf8_join_guest_paths(parent_backing.path, node.info_.name);
  }
  Layer& write = *layers_[write_layer_];
  Layer& from = *layers_[source.layer];
  const std::string partial = final_path + std::string(kPartialSuffix);
  auto remove_partial = [&] {
    if (auto removed = write.Remove(partial);
        !removed && CodeOf(removed.error()) != FileSystemError::kNotFound) {
      REXFS_WARN("cannot remove '{}', {}", partial, removed.error().message);
    }
  };
  remove_partial();
  auto fail = [&](const std::string& cause) {
    remove_partial();
    return Err(
        BuildError(FileSystemError::kIO,
                   std::format("cannot copy '{}' into the write overlay, {}", guest_path, cause)));
  };
  if (auto created = write.Create(partial, FileAttributes::kNormal); !created) {
    return fail(created.error().message);
  }
  {
    auto reader = from.Open(source.path, Access::kReadAccess | Access::kReadData);
    if (!reader) {
      return fail(reader.error().message);
    }
    auto writer = write.Open(partial, Access::kWriteAccess | Access::kWriteData);
    if (!writer) {
      return fail(writer.error().message);
    }
    std::vector<u8> buffer(static_cast<size_t>(std::min<u64>(size, kChunk)));
    for (u64 offset = 0; offset < size;) {
      const size_t want = static_cast<size_t>(std::min<u64>(buffer.size(), size - offset));
      auto count = (*reader)->Read(std::span<u8>(buffer.data(), want), offset);
      if (!count) {
        return fail(count.error().message);
      }
      if (*count == 0) {
        return fail(std::format("the source ended at {} of {} bytes", offset, size));
      }
      auto written = (*writer)->Write(std::span<const u8>(buffer.data(), *count), offset);
      if (!written) {
        return fail(written.error().message);
      }
      if (*written != *count) {
        return fail(std::format("a write stopped at {} of {} bytes", offset + *written, size));
      }
      offset += *count;
    }
    if (auto flushed = (*writer)->Flush(); !flushed) {
      return fail(flushed.error().message);
    }
  }
  if (auto moved = write.Move(partial, final_path, false); !moved) {
    return fail(moved.error().message);
  }
  std::lock_guard lock(mutex_);
  node.backings_.insert(node.backings_.begin(), Backing{write_layer_, final_path});
  node.info_.attributes &= ~FileAttributes::kReadOnly;
  ++node.generation_;
  return Ok();
}

Result<u64> Provider::CopyUpTree(Node& node) {
  u64 total = 0;
  if (node.IsDirectory()) {
    for (const std::unique_ptr<Node>& child : node.GetChildren()) {
      REX_TRY(const u64 copied, CopyUpTree(*child));
      total += copied;
    }
    return total;
  }
  if (!node.FindBacking(write_layer_)) {
    const u64 size = node.info_.size;
    REX_TRY_VOID(CopyUpNode(node, false));
    total += size;
  }
  return total;
}

bool Provider::IsWhiteout(std::string_view path) const {
  std::lock_guard lock(mutex_);
  if (whiteouts_.empty()) {
    return false;
  }
  const std::string lower = string::utf8_lower_ascii(path);
  std::string_view prefix = lower;
  while (!prefix.empty()) {
    if (whiteouts_.contains(std::string(prefix))) {
      return true;
    }
    const size_t separator = prefix.find_last_of('\\');
    if (separator == std::string_view::npos) {
      break;
    }
    prefix = prefix.substr(0, separator);
  }
  return false;
}

void Provider::Detach(std::unique_ptr<Node> node) {
  std::lock_guard lock(mutex_);
  detached_.push_back(std::move(node));
}

void Provider::ReleaseDetached() {
  std::lock_guard lock(mutex_);
  std::erase_if(detached_,
                [](const std::unique_ptr<Node>& node) { return node->GetOpenCount() == 0; });
}

void Provider::lock_shared() {
  std::unique_lock lock(lock_mutex_);
  const std::thread::id self = std::this_thread::get_id();
  lock_changed_.wait(lock,
                     [&] { return locks_released_ || lock_depth_ == 0 || lock_owner_ == self; });
  ++operations_;
}

void Provider::unlock_shared() {
  std::lock_guard lock(lock_mutex_);
  if (--operations_ == 0) {
    lock_changed_.notify_all();
  }
}

bool Provider::LockExclusive() {
  std::unique_lock lock(lock_mutex_);
  const std::thread::id self = std::this_thread::get_id();
  if (!locks_released_ && lock_depth_ > 0 && lock_owner_ == self) {
    ++lock_depth_;
    return true;
  }
  lock_changed_.wait(lock, [&] { return locks_released_ || lock_depth_ == 0; });
  if (locks_released_) {
    return false;
  }
  lock_owner_ = self;
  lock_depth_ = 1;
  lock_changed_.wait(lock, [&] { return locks_released_ || operations_ == 0; });
  return !locks_released_;
}

bool Provider::UnlockExclusive() {
  std::lock_guard lock(lock_mutex_);
  if (lock_depth_ == 0 || lock_owner_ != std::this_thread::get_id()) {
    return false;
  }
  if (--lock_depth_ == 0) {
    lock_owner_ = {};
    lock_changed_.notify_all();
  }
  return true;
}

void Provider::ReleaseLocks() {
  std::lock_guard lock(lock_mutex_);
  locks_released_ = true;
  lock_depth_ = 0;
  lock_owner_ = {};
  lock_changed_.notify_all();
}

}  // namespace rex::filesystem
