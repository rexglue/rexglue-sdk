#include "filesystem/file_system.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <system_error>
#include <utility>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/mount.h>
#include <rex/filesystem/directory.h>
#include <rex/filesystem/file.h>
#include <rex/logging/log_category.h>
#include <rex/result.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

#include "filesystem/container.h"
#include "filesystem/node_file.h"

namespace rex::filesystem {

namespace {

constexpr std::string_view kGamePartition = "\\Device\\Harddisk0\\Partition1";
constexpr std::string_view kUpdatePartition = "\\Device\\Harddisk0\\PartitionUpdate";
constexpr std::string_view kHarddisk = "\\Device\\Harddisk0";
constexpr size_t kMaxLinkDepth = 64;

Access ExpandAccess(Access access) {
  if (HasFlags(access, Access::kReadAccess)) {
    access |= Access::kReadData;
  }
  if (HasFlags(access, Access::kWriteAccess)) {
    access |= Access::kWriteData;
  }
  if (HasFlags(access, Access::kAllAccess)) {
    access |= Access::kReadData | Access::kWriteData;
  }
  return access;
}

bool StartsWithComponents(std::string_view path, std::string_view prefix) {
  if (!string::utf8_starts_with_case(path, prefix)) {
    return false;
  }
  return path.size() == prefix.size() || prefix.ends_with('\\') || path[prefix.size()] == '\\';
}

template <typename Range, typename Name>
auto FindLongest(Range& range, std::string_view path, Name name) {
  auto best = range.end();
  for (auto it = range.begin(); it != range.end(); ++it) {
    const std::string_view candidate = name(*it);
    if (StartsWithComponents(path, candidate) &&
        (best == range.end() || candidate.size() > std::string_view(name(*best)).size())) {
      best = it;
    }
  }
  return best;
}

Result<ProviderType> DescribeSource(const std::filesystem::path& path,
                                    const std::filesystem::file_status& status) {
  if (std::filesystem::is_directory(status)) {
    return ProviderType::kHostDirectory;
  }
  return DetectProviderType(path);
}

}  // namespace

Result<FileSystem::Resolved> FileSystem::ResolveMount(std::string_view path,
                                                      bool log_missing) const {
  std::string resolved = string::utf8_canonicalize_guest_path(path);
  for (size_t depth = 0;; ++depth) {
    const auto link = FindLongest(
        links_, resolved, [](const auto& entry) -> const std::string& { return entry.first; });
    if (link == links_.end()) {
      break;
    }
    if (depth == kMaxLinkDepth) {
      return Err<Resolved>(
          BuildError(FileSystemError::kInvalidPath, std::format("links of '{}' do not end", path)));
    }
    resolved = link->second + resolved.substr(link->first.size());
  }
  const auto provider =
      FindLongest(providers_, resolved,
                  [](const auto& entry) -> std::string_view { return entry->GetMountPath(); });
  if (provider == providers_.end()) {
    if (log_missing) {
      REXFS_ERROR("no mount covers '{}'", path);
    }
    return Err<Resolved>(
        BuildError(FileSystemError::kNoMount, std::format("no mount covers '{}'", path)));
  }
  return Resolved{provider->get(), resolved.substr((*provider)->GetMountPath().size())};
}

Result<Node*> FileSystem::ResolveNode(std::string_view path) const {
  REX_TRY(Resolved resolved, ResolveMount(path));
  Node* node = resolved.provider->Resolve(resolved.relative);
  if (!node) {
    REXFS_DEBUG("'{}' is not on mount '{}'", path, resolved.provider->GetMountPath());
    const std::string folder = string::utf8_find_base_guest_path(resolved.relative);
    Node* parent =
        folder.empty() ? &resolved.provider->GetRoot() : resolved.provider->Resolve(folder);
    const FileSystemError code = parent && parent->IsDirectory() ? FileSystemError::kNotFound
                                                                 : FileSystemError::kPathNotFound;
    return Err<Node*>(BuildError(code, std::format("'{}' does not exist", path)));
  }
  REXFS_TRACE("'{}' resolves to '{}'", path, node->GetAbsolutePath());
  return node;
}

std::unique_lock<std::recursive_mutex> FileSystem::LockMount(std::string_view path) const {
  auto resolved = ResolveMount(path, false);
  if (!resolved) {
    return {};
  }
  return std::unique_lock(resolved->provider->GetMutex());
}

Result<Node*> FileSystem::CreatePath(Node* root, std::string_view path, FileAttributes attributes) {
  Provider* provider = nullptr;
  std::string relative;
  if (root) {
    relative = path;
  } else {
    REX_TRY(Resolved resolved, ResolveMount(path));
    provider = resolved.provider;
    relative = std::move(resolved.relative);
  }
  const std::vector<std::string_view> parts = string::utf8_split_path(relative);
  if (parts.empty()) {
    return Err<Node*>(
        BuildError(FileSystemError::kInvalidPath, std::format("'{}' names a mount root", path)));
  }
  Node* parent = root ? root : &provider->GetRoot();
  std::string partial;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    partial = string::utf8_join_guest_paths(partial, parts[i]);
    Node* child = provider ? provider->Resolve(partial) : parent->GetChild(parts[i]);
    if (!child) {
      REX_TRY(child, parent->CreateChild(parts[i], FileAttributes::kDirectory));
    }
    parent = child;
  }
  return parent->CreateChild(parts.back(), attributes);
}

Result<Opened> FileSystem::OpenFrom(Node* root, std::string_view requested,
                                    const OpenOptions& options, bool retried) {
  std::lock_guard lock(mutex_);
  const std::string canonical = string::utf8_canonicalize_guest_path(requested);
  const std::string_view path = canonical;
  const auto mount_lock = root ? std::unique_lock(root->GetProvider().GetMutex()) : LockMount(path);
  Access access = ExpandAccess(options.access);
  auto not_found = [&] {
    return Err<Opened>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' does not exist", path)));
  };
  auto path_not_found = [&] {
    return Err<Opened>(BuildError(FileSystemError::kPathNotFound,
                                  std::format("a folder of '{}' does not exist", path)));
  };

  Node* parent = nullptr;
  Node* node = nullptr;
  const std::string base = string::utf8_find_base_guest_path(path);
  if (root) {
    Provider& provider = root->GetProvider();
    parent = base.empty() ? root
                          : provider.Resolve(string::utf8_join_guest_paths(root->GetPath(), base));
    if (!parent || !parent->IsDirectory()) {
      return path_not_found();
    }
    node = provider.Resolve(string::utf8_join_guest_paths(root->GetPath(), path));
  } else {
    if (!base.empty()) {
      auto resolved_parent = ResolveNode(base);
      if (!resolved_parent) {
        const bool missing = CodeOf(resolved_parent.error()) == FileSystemError::kNotFound;
        return missing ? path_not_found() : Err<Opened>(resolved_parent.error());
      }
      parent = *resolved_parent;
      if (!parent->IsDirectory()) {
        return path_not_found();
      }
    }
    if (auto resolved = ResolveNode(path)) {
      node = *resolved;
    }
  }

  if (node) {
    if (node->IsDirectory() && options.require_file) {
      return Err<Opened>(
          BuildError(FileSystemError::kIsDirectory, std::format("'{}' is a directory", path)));
    }
    if (parent && parent->HasChildVanished(*node)) {
      parent->RemoveChild(*node);
      node = nullptr;
    }
  }

  switch (options.disposition) {
    case Disposition::kOpen:
    case Disposition::kOverwrite:
      if (!node) {
        return not_found();
      }
      break;
    case Disposition::kCreate:
      if (node) {
        return Err<Opened>(BuildError(FileSystemError::kExists, std::format("'{}' exists", path)));
      }
      break;
    default:
      break;
  }

  const bool wants_write =
      HasFlags(access, Access::kWriteData) || HasFlags(access, Access::kAppendData);
  if (wants_write && ((parent && parent->IsReadOnly()) || (node && node->IsReadOnly()))) {
    REXFS_WARN("'{}' is read only, opening it for read", path);
    access = Access::kReadAccess | Access::kReadData;
  }

  auto replace = [&](OpenAction replaced) -> Result<OpenAction> {
    if (!node->Truncate()) {
      if (!node->Delete()) {
        return Err<OpenAction>(
            BuildError(FileSystemError::kAccessDenied, std::format("cannot replace '{}'", path)));
      }
      node = nullptr;
    }
    return replaced;
  };

  OpenAction action = OpenAction::kCreated;
  if (node) {
    switch (options.disposition) {
      case Disposition::kCreate:
        std::unreachable();
      case Disposition::kSupersede: {
        REX_TRY(action, replace(OpenAction::kSuperseded));
        break;
      }
      case Disposition::kOpen:
      case Disposition::kOpenIf:
        action = OpenAction::kOpened;
        break;
      case Disposition::kOverwrite:
      case Disposition::kOverwriteIf: {
        REX_TRY(action, replace(OpenAction::kOverwritten));
        break;
      }
    }
  }

  if (!node) {
    const FileAttributes attributes =
        options.create_directory ? FileAttributes::kDirectory : FileAttributes::kNormal;
    auto created = CreatePath(root, path, attributes);
    if (!created) {
      const bool exists = CodeOf(created.error()) == FileSystemError::kExists;
      if (exists && options.disposition != Disposition::kCreate && !retried) {
        return OpenFrom(root, requested, options, true);
      }
      return Err<Opened>(
          BuildError(exists ? FileSystemError::kExists : FileSystemError::kAccessDenied,
                     created.error().message));
    }
    node = *created;
  }

  REX_TRY(std::unique_ptr<NodeStream> stream, node->Open(access));
  return Opened{std::make_unique<NodeFile>(*node, access, std::move(stream)), action};
}

Result<void> FileSystem::Mount(const MountEntry& entry) {
  return MountWithScratch(entry, {});
}

Result<void> FileSystem::MountWithScratch(const MountEntry& entry,
                                          const std::filesystem::path& scratch_root) {
  std::lock_guard lock(mutex_);
  if (std::ranges::any_of(providers_, [&](const auto& p) {
        return string::utf8_equal_case(p->GetMountPath(), entry.path);
      })) {
    return Err(
        BuildError(FileSystemError::kMountExists, std::format("'{}' is mounted", entry.path)));
  }
  REX_TRY(std::unique_ptr<Provider> provider, Provider::Create(entry, scratch_root));
  providers_.push_back(std::move(provider));
  REXFS_DEBUG("mounted '{}' at '{}'", string::PathToUTF8(entry.source), entry.path);
  return Ok();
}

Result<void> FileSystem::Unmount(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(
      providers_, [&](const auto& p) { return string::utf8_equal_case(p->GetMountPath(), path); });
  if (it == providers_.end()) {
    return Err(BuildError(FileSystemError::kNoMount, std::format("'{}' is not mounted", path)));
  }
  REXFS_DEBUG("unmounted '{}'", path);
  providers_.erase(it);
  return Ok();
}

std::vector<MountEntry> FileSystem::GetMounts() const {
  std::lock_guard lock(mutex_);
  std::vector<MountEntry> result;
  result.reserve(providers_.size());
  for (const auto& provider : providers_) {
    result.push_back(provider->GetEntry());
  }
  return result;
}

Result<void> FileSystem::Link(std::string_view link, std::string_view target) {
  std::lock_guard lock(mutex_);
  if (std::ranges::any_of(
          links_, [&](const auto& entry) { return string::utf8_equal_case(entry.first, link); })) {
    return Err(BuildError(FileSystemError::kExists, std::format("link '{}' exists", link)));
  }
  links_.emplace_back(link, target);
  REXFS_DEBUG("linked '{}' to '{}'", link, target);
  return Ok();
}

Result<void> FileSystem::Unlink(std::string_view link) {
  std::lock_guard lock(mutex_);
  const auto it = std::ranges::find_if(
      links_, [&](const auto& entry) { return string::utf8_equal_case(link, entry.first); });
  if (it == links_.end()) {
    return Err(BuildError(FileSystemError::kNotFound, std::format("no link '{}'", link)));
  }
  REXFS_DEBUG("unlinked '{}' from '{}'", it->first, it->second);
  links_.erase(it);
  return Ok();
}

std::optional<std::string> FileSystem::FindLink(std::string_view path) const {
  std::lock_guard lock(mutex_);
  const auto it = FindLongest(links_, path,
                              [](const auto& entry) -> const std::string& { return entry.first; });
  if (it == links_.end()) {
    return std::nullopt;
  }
  return it->second;
}

Result<void> FileSystem::ConfigureStandardMounts(const StandardMounts& mounts) {
  std::lock_guard lock(mutex_);
  Clear();
  const std::filesystem::path& game_root = mounts.game_root;
  std::error_code ec;
  ProviderType game_type = ProviderType::kProvider;
  std::filesystem::path game_path;
  if (!mounts.provider) {
    game_path = std::filesystem::absolute(game_root, ec);
    const std::filesystem::file_status status = std::filesystem::status(game_path, ec);
    if (game_root.empty() ||
        (!std::filesystem::is_regular_file(status) && !std::filesystem::is_directory(status))) {
      return Err(BuildError(
          FileSystemError::kNotFound,
          std::format(
              "game_data_root '{}' is not a folder, an STFS or SVOD package or a GDFX image",
              string::PathToUTF8(game_root))));
    }
    auto detected = DescribeSource(game_path, status);
    if (!detected) {
      return Err(BuildError(
          CodeOf(detected.error()),
          std::format("game_data_root cannot be mounted, {}", detected.error().message)));
    }
    game_type = *detected;
  }
  MountEntry game_entry{std::string(kGamePartition),
                        game_type,
                        game_path,
                        mounts.game_flags,
                        {},
                        mounts.provider,
                        mounts.vfs_overlays,
                        mounts.vfs_write_overlay};
  if (auto mounted = MountWithScratch(game_entry, mounts.scratch_root); !mounted) {
    return Err(BuildError(CodeOf(mounted.error()), std::format("game source cannot be mounted, {}",
                                                               mounted.error().message)));
  }
  REX_TRY_VOID(Link("game:", kGamePartition));
  REX_TRY_VOID(Link("d:", kGamePartition));

  if (!mounts.update_root.empty()) {
    const std::filesystem::path update_path = std::filesystem::absolute(mounts.update_root, ec);
    const std::filesystem::file_status update_status = std::filesystem::status(update_path, ec);
    if (std::filesystem::exists(update_status)) {
      auto mounted = [&]() -> Result<void> {
        REX_TRY(ProviderType type, DescribeSource(update_path, update_status));
        return Mount(
            {std::string(kUpdatePartition), type, update_path, MountFlags::kNone, {}, {}, {}, {}});
      }();
      if (mounted) {
        REX_TRY_VOID(Link("update:", kUpdatePartition));
      } else {
        REXFS_WARN("update_data_root is not mounted, {}", mounted.error().message);
      }
    }
  }

  return Mount({std::string(kHarddisk),
                ProviderType::kNull,
                {},
                MountFlags::kWritable,
                {"\\Partition0", "\\Cache0", "\\Cache1"},
                {},
                {},
                {}});
}

Result<Provider*> FileSystem::FindMount(std::string_view mount_path) const {
  REX_TRY(Resolved resolved, ResolveMount(mount_path));
  if (!string::utf8_split_path(resolved.relative).empty()) {
    return Err<Provider*>(
        BuildError(FileSystemError::kNoMount, std::format("'{}' is not a mount", mount_path)));
  }
  return resolved.provider;
}

Result<void> FileSystem::AddVFSOverlay(std::string_view mount_path, MountSource source) {
  std::lock_guard lock(mutex_);
  REX_TRY(Provider * provider, FindMount(mount_path));
  return provider->AddVFSOverlay(std::move(source));
}

Result<void> FileSystem::RemoveVFSOverlay(std::string_view mount_path, const MountSource& source) {
  std::lock_guard lock(mutex_);
  REX_TRY(Provider * provider, FindMount(mount_path));
  return provider->RemoveVFSOverlay(source);
}

void FileSystem::Clear() {
  std::lock_guard lock(mutex_);
  providers_.clear();
  links_.clear();
}

Result<Opened> FileSystem::Open(std::string_view path, const OpenOptions& options) {
  return OpenFrom(nullptr, path, options);
}

Result<Opened> FileSystem::OpenRelative(IFile& root, std::string_view path,
                                        const OpenOptions& options) {
  auto* file = dynamic_cast<NodeFile*>(&root);
  if (!file) {
    return Err<Opened>(BuildError(FileSystemError::kInvalidPath,
                                  "the root file was not opened by this mount table"));
  }
  return OpenFrom(&file->GetNode(), path, options);
}

Result<FileStat> FileSystem::Stat(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  return node->GetInfo();
}

Result<std::unique_ptr<IDirectory>> FileSystem::List(std::string_view path,
                                                     std::string_view pattern) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  if (!node->IsDirectory()) {
    return Err<std::unique_ptr<IDirectory>>(
        BuildError(FileSystemError::kNotDirectory, std::format("'{}' is not a directory", path)));
  }
  return std::unique_ptr<IDirectory>(std::make_unique<NodeDirectory>(*node, pattern));
}

Result<void> FileSystem::CreateDirectories(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  if (auto node = ResolveNode(path)) {
    if (!(*node)->IsDirectory()) {
      return Err(BuildError(FileSystemError::kNotDirectory, std::format("'{}' is a file", path)));
    }
    return Ok();
  }
  REX_TRY_VOID(CreatePath(nullptr, path, FileAttributes::kDirectory));
  return Ok();
}

Result<void> FileSystem::Remove(std::string_view path) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(path);
  REX_TRY(Node * node, ResolveNode(path));
  return node->Delete();
}

Result<void> FileSystem::Rename(std::string_view from, std::string_view to, bool replace_existing) {
  std::lock_guard lock(mutex_);
  const auto mount_lock = LockMount(from);
  REX_TRY(Node * node, ResolveNode(from));
  return Move(*node, to, replace_existing, nullptr);
}

Result<void> FileSystem::Rename(IFile& file, std::string_view to, bool replace_existing,
                                IFile* root) {
  std::lock_guard lock(mutex_);
  Node& node = static_cast<NodeFile&>(file).GetNode();
  const std::unique_lock mount_lock(node.GetProvider().GetMutex());
  return Move(node, to, replace_existing,
              root ? &static_cast<NodeFile*>(root)->GetNode() : nullptr);
}

Result<void> FileSystem::Move(Node& node, std::string_view to, bool replace_existing, Node* root) {
  const std::string target = string::utf8_canonicalize_guest_path(to);
  const std::string base = string::utf8_find_base_guest_path(target);
  const std::string name(string::utf8_find_name_from_guest_path(target));
  Node* parent = nullptr;
  if (root) {
    parent =
        base.empty()
            ? root
            : root->GetProvider().Resolve(string::utf8_join_guest_paths(root->GetPath(), base));
  } else if (base.empty()) {
    parent = node.GetParent();
  } else {
    REX_TRY(Resolved resolved, ResolveMount(base));
    if (resolved.provider != &node.GetProvider()) {
      return Err(
          BuildError(FileSystemError::kNotSameDevice,
                     std::format("'{}' is not on the mount of '{}'", to, node.GetAbsolutePath())));
    }
    parent = resolved.provider->Resolve(resolved.relative);
  }
  if (root && &root->GetProvider() != &node.GetProvider()) {
    return Err(
        BuildError(FileSystemError::kNotSameDevice,
                   std::format("'{}' is not on the mount of '{}'", to, node.GetAbsolutePath())));
  }
  if (!parent || !parent->IsDirectory()) {
    return Err(BuildError(FileSystemError::kNotFound,
                          std::format("the folder of '{}' does not exist", to)));
  }
  if (name.empty()) {
    return Err(BuildError(FileSystemError::kInvalidPath, std::format("'{}' has no name", to)));
  }
  return node.MoveTo(*parent, name, replace_existing);
}

Result<VolumeStat> FileSystem::GetVolume(std::string_view path) {
  std::lock_guard lock(mutex_);
  REX_TRY(Resolved resolved, ResolveMount(path));
  return resolved.provider->GetVolume();
}

}  // namespace rex::filesystem
