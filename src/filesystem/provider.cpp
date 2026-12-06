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

Result<void> Provider::BuildChildren(Node& folder, HostIDs& ancestors, u32 depth) {
  if (depth > kMaxDepth) {
    return Err(BuildError(
        FileSystemError::kInvalidPath,
        std::format("'{}' is nested deeper than {} levels", folder.GetAbsolutePath(), kMaxDepth)));
  }
  std::unordered_map<Node*, HostIDs> folders;
  const std::vector<Backing> backings = folder.backings_;
  for (const Backing& backing : backings) {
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
      const Backing found{backing.layer, string::utf8_join_guest_paths(backing.path, name)};
      if (!child) {
        child = folder.AddChild(std::make_unique<Node>(*this, &folder, child_path, entry.info,
                                                       std::vector<Backing>{found}));
      } else if (child->IsDirectory() == is_directory) {
        child->backings_.push_back(found);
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
    const auto built = BuildChildren(*child, ancestors, depth + 1);
    ancestors.resize(mark);
    if (!built) {
      return built;
    }
  }
  return Ok();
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
