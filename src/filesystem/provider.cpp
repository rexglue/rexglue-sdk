#include "filesystem/provider.h"

#include <algorithm>
#include <array>
#include <format>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/logging/log_category.h>
#include <rex/string/path.h>
#include <rex/string/text.h>

#include "filesystem/container.h"
#include "filesystem/container_layer.h"
#include "filesystem/host_layer.h"
#include "filesystem/null_layer.h"

namespace rex::filesystem {

namespace {

constexpr u32 kMaxDepth = 128;

bool TypeMatches(ProviderType type, ContainerType found) {
  if (type == ProviderType::kDiscImage) {
    return found == ContainerType::kGDFX;
  }
  return found == ContainerType::kSTFS || found == ContainerType::kSVOD;
}

Result<std::unique_ptr<Layer>> MakeSourceLayer(const MountSource& source) {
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

Provider::~Provider() = default;

Result<std::unique_ptr<Provider>> Provider::Create(const MountEntry& entry,
                                                   const std::filesystem::path&) {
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
      provider->layers_.push_back(std::make_unique<ContainerLayer>(std::move(container)));
      break;
    }
    case ProviderType::kNull: {
      const bool writable = HasFlags(entry.flags, MountFlags::kWritable);
      provider->layers_.push_back(std::make_unique<NullLayer>(entry.null_paths, writable));
      provider->write_layer_ = writable ? 0 : kNoLayer;
      break;
    }
  }
  if (!provider->layers_.empty() && !entry.vfs_overlays.empty()) {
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
  if (provider->layers_.empty()) {
    return Err<std::unique_ptr<Provider>>(BuildError(
        FileSystemError::kUnsupported, std::format("mount '{}' names provider type {}", entry.path,
                                                   std::to_underlying(entry.type))));
  }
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
  const auto found = std::ranges::find_if(
      entry_.vfs_overlays, [&](const MountSource& overlay) { return overlay.path == source.path; });
  if (found == entry_.vfs_overlays.end()) {
    return Err(BuildError(
        FileSystemError::kNotFound,
        std::format("no VFS overlay '{}' on '{}'", string::PathToUTF8(source.path), entry_.path)));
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
  return layers_.back()->GetVolume();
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
  whiteouts_.insert(string::utf8_lower_ascii(path));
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

}  // namespace rex::filesystem
