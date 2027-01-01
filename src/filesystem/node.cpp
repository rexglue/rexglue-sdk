#include "filesystem/node.h"

#include <algorithm>
#include <format>
#include <mutex>

#include <rex/types.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/result.h>
#include <rex/string/text.h>
#include <rex/string/path.h>

#include "filesystem/layer.h"
#include "filesystem/provider.h"
#include "filesystem/wildcard.h"

namespace rex::filesystem {

namespace {

constexpr u32 kStatusDeletePending = 0xC0000056;

void CopySizeAndTimes(const FileInfo& from, FileInfo& to) {
  to.size = from.size;
  to.allocation_size = from.allocation_size;
  to.create_time = from.create_time;
  to.access_time = from.access_time;
  to.write_time = from.write_time;
}

bool HoldsOutside(const Node& node, u32 layer) {
  if (std::ranges::any_of(node.GetBackings(),
                          [&](const Backing& backing) { return backing.layer != layer; })) {
    return true;
  }
  return std::ranges::any_of(node.GetChildren(), [&](const std::unique_ptr<Node>& child) {
    return HoldsOutside(*child, layer);
  });
}

/** Returns the share bits of what an access reads, writes and deletes. */
ShareAccess GetUsedAccess(Access access) {
  constexpr Access kExecuteData{0x00000020};
  constexpr Access kReads = Access::kReadData | Access::kReadAccess | Access::kExecuteAccess |
                            kExecuteData | Access::kAllAccess;
  constexpr Access kWrites =
      Access::kWriteData | Access::kAppendData | Access::kWriteAccess | Access::kAllAccess;
  constexpr Access kDeletes = kDeleteAccess | Access::kAllAccess;
  ShareAccess used = ShareAccess::kNone;
  if ((access & kReads) != Access::kNone) {
    used |= ShareAccess::kRead;
  }
  if ((access & kWrites) != Access::kNone) {
    used |= ShareAccess::kWrite;
  }
  if ((access & kDeletes) != Access::kNone) {
    used |= ShareAccess::kDelete;
  }
  return used;
}

constexpr std::array<ShareAccess, 3> kShareBits{ShareAccess::kRead, ShareAccess::kWrite,
                                                ShareAccess::kDelete};

/** Follows a node from the layer it was opened on to the write layer after a copy. */
class LayeredStream final : public NodeStream {
 public:
  LayeredStream(Node& target, Access access, std::unique_ptr<NodeStream> inner, u32 generation)
      : target_(target), access_(access), inner_(std::move(inner)), generation_(generation) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    REX_TRY(NodeStream * inner, Follow());
    return inner->Read(buffer, offset);
  }

  [[nodiscard]] Result<size_t> Write(std::span<const u8> buffer, u64 offset) override {
    REX_TRY_VOID(target_.GetProvider().CopyUp(target_));
    REX_TRY(NodeStream * inner, Follow());
    REX_TRY(const size_t count, inner->Write(buffer, offset));
    if (count != 0) {
      target_.GrowSize(offset + count);
    }
    return count;
  }

  [[nodiscard]] Result<void> SetLength(u64 length) override {
    REX_TRY_VOID(target_.GetProvider().CopyUp(target_));
    REX_TRY(NodeStream * inner, Follow());
    REX_TRY_VOID(inner->SetLength(length));
    target_.SetSize(length);
    return Ok();
  }

  [[nodiscard]] Result<void> Flush() override {
    REX_TRY(NodeStream * inner, Follow());
    return inner->Flush();
  }

  [[nodiscard]] Result<std::span<const u8>> GetBytes() override {
    REX_TRY(NodeStream * inner, Follow());
    return inner->GetBytes();
  }

 private:
  [[nodiscard]] Result<NodeStream*> Follow() {
    std::lock_guard lock(mutex_);
    if (target_.GetGeneration() != generation_) {
      u32 generation = 0;
      REX_TRY(std::unique_ptr<NodeStream> reopened, target_.OpenBacking(access_, &generation));
      retired_.push_back(std::move(inner_));
      inner_ = std::move(reopened);
      generation_ = generation;
    }
    return inner_.get();
  }

  Node& target_;
  Access access_;
  std::mutex mutex_;
  std::unique_ptr<NodeStream> inner_;
  u32 generation_;
  std::vector<std::unique_ptr<NodeStream>> retired_;
};

}  // namespace

bool CanRead(Access access) {
  return (access & (Access::kReadAccess | Access::kReadData)) != Access::kNone;
}

bool CanWrite(Access access) {
  return (access & (Access::kWriteAccess | Access::kWriteData | Access::kAppendData)) !=
         Access::kNone;
}

bool CanSetLength(Access access) {
  return (access & (Access::kWriteAccess | Access::kWriteData)) != Access::kNone;
}

bool IsSafeName(std::string_view name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find_first_of("\\/:") == std::string_view::npos;
}

rex::Error BuildDeletePendingError(std::string_view path) {
  return {ErrorCategory::kRuntime, std::format("'{}' is marked for deletion", path),
          static_cast<int>(kStatusDeletePending)};
}

Result<size_t> NodeStream::Write(std::span<const u8> buffer, u64 offset) {
  (void)buffer;
  (void)offset;
  return Err<size_t>(BuildError(FileSystemError::kAccessDenied, "the layer has no writes"));
}

Result<void> NodeStream::SetLength(u64 length) {
  (void)length;
  return Err(BuildError(FileSystemError::kUnsupported, "the layer has no size change"));
}

Result<void> NodeStream::Flush() {
  return Ok();
}

Result<std::span<const u8>> NodeStream::GetBytes() {
  return Err<std::span<const u8>>(
      BuildError(FileSystemError::kUnsupported, "the layer has no view"));
}

Node::Node(Provider& provider, Node* parent, std::string path, const FileInfo& info,
           std::vector<Backing> backings)
    : info_(info), backings_(std::move(backings)), provider_(&provider), parent_(parent) {
  info_.path = std::move(path);
  info_.absolute_path = string::utf8_join_guest_paths(provider.GetMountPath(), info_.path);
}

Node::~Node() = default;

bool Node::IsReadOnly() const {
  return provider_->IsReadOnly();
}

Result<void> Node::SetDeleteOnClose(bool delete_on_close) {
  std::lock_guard lock(provider_->GetMutex());
  if (delete_on_close) {
    if (!parent_ || IsReadOnly()) {
      return Err(BuildError(FileSystemError::kAccessDenied,
                            std::format("'{}' cannot be deleted", info_.absolute_path)));
    }
    if (HasChildren()) {
      return Err(BuildError(FileSystemError::kDirectoryNotEmpty,
                            std::format("'{}' is not empty", info_.absolute_path)));
    }
  }
  delete_on_close_ = delete_on_close;
  return Ok();
}

bool Node::IsDeletePending() const {
  std::lock_guard lock(provider_->GetMutex());
  return delete_on_close_;
}

Result<void> Node::CheckShare(Access access, ShareAccess share) const {
  std::lock_guard lock(provider_->GetMutex());
  const ShareAccess used = GetUsedAccess(access);
  if (used == ShareAccess::kNone || !provider_->ChecksShare() || IsReadOnly() ||
      (!parent_ && provider_->HasRawRoot())) {
    return Ok();
  }
  for (size_t i = 0; i < kShareBits.size(); ++i) {
    if ((HasFlags(used, kShareBits[i]) && share_counts_.shared[i] < share_counts_.open) ||
        (share_counts_.used[i] != 0 && !HasFlags(share, kShareBits[i]))) {
      return Err(BuildError(
          FileSystemError::kSharingViolation,
          std::format("a share access on '{}' refuses the request", info_.absolute_path)));
    }
  }
  return Ok();
}

void Node::AddShare(Access access, ShareAccess share) {
  CountShare(access, share, 1);
}

void Node::RemoveShare(Access access, ShareAccess share) {
  CountShare(access, share, ~u32{0});
}

void Node::CountShare(Access access, ShareAccess share, u32 step) {
  std::lock_guard lock(provider_->GetMutex());
  const ShareAccess used = GetUsedAccess(access);
  if (used == ShareAccess::kNone) {
    return;
  }
  share_counts_.open += step;
  for (size_t i = 0; i < kShareBits.size(); ++i) {
    if (HasFlags(used, kShareBits[i])) {
      share_counts_.used[i] += step;
    }
    if (HasFlags(share, kShareBits[i])) {
      share_counts_.shared[i] += step;
    }
  }
}

bool Node::HasChildren() {
  std::erase_if(children_, [&](const std::unique_ptr<Node>& child) {
    return child->open_count_ == 0 && HasChildVanished(*child);
  });
  return !children_.empty();
}

FileInfo Node::GetInfo() const {
  std::lock_guard lock(provider_->GetMutex());
  return info_;
}

Node* Node::GetChild(std::string_view name) {
  std::lock_guard lock(provider_->GetMutex());
  const auto it = std::ranges::find_if(children_, [&](const std::unique_ptr<Node>& child) {
    return child->info_.name.size() == name.size() &&
           string::utf8_equal_ignore_case(child->info_.name, name);
  });
  return it == children_.end() ? nullptr : it->get();
}

Node* Node::ResolvePath(std::string_view path) {
  Node* node = this;
  for (std::string_view part : string::utf8_split_path(path)) {
    node = node->GetChild(part);
    if (!node) {
      return nullptr;
    }
  }
  return node;
}

Node* Node::IterateChildren(const WildcardMatcher& matcher, u64* sequence, u64* position) {
  std::lock_guard lock(provider_->GetMutex());
  auto it =
      std::ranges::upper_bound(children_, *sequence, {},
                               [](const std::unique_ptr<Node>& child) { return child->sequence_; });
  for (; it != children_.end(); ++it) {
    Node& child = **it;
    *sequence = child.sequence_;
    *position = static_cast<u64>(it - children_.begin()) + 1;
    if (matcher.Match(child.info_.name)) {
      return &child;
    }
  }
  return nullptr;
}

Node* Node::AppendChild(std::unique_ptr<Node> child) {
  child->sequence_ = ++last_sequence_;
  return children_.emplace_back(std::move(child)).get();
}

Node* Node::AddChild(std::unique_ptr<Node> child) {
  std::lock_guard lock(provider_->GetMutex());
  return AppendChild(std::move(child));
}

void Node::RemoveChild(Node& child) {
  std::lock_guard lock(provider_->GetMutex());
  const auto it = std::ranges::find_if(
      children_, [&](const std::unique_ptr<Node>& entry) { return entry.get() == &child; });
  if (it == children_.end()) {
    return;
  }
  std::unique_ptr<Node> removed = std::move(*it);
  children_.erase(it);
  if (removed->open_count_ == 0) {
    return;
  }
  for (Node* node = this; node; node = node->parent_) {
    node->open_count_ -= removed->open_count_;
  }
  removed->parent_ = nullptr;
  provider_->Detach(std::move(removed));
}

void Node::AddOpen() {
  std::lock_guard lock(provider_->GetMutex());
  for (Node* node = this; node; node = node->parent_) {
    ++node->open_count_;
  }
}

void Node::ReleaseOpen() {
  Provider& provider = *provider_;
  std::lock_guard lock(provider.GetMutex());
  for (Node* node = this; node; node = node->parent_) {
    --node->open_count_;
  }
  if (open_count_ == 0 && delete_on_close_ && parent_) {
    delete_on_close_ = false;
    if (auto deleted = parent_->DeleteChild(*this); !deleted) {
      REXFS_WARN("delete on close of '{}' failed, {}", info_.absolute_path,
                 deleted.error().message);
    }
  }
  provider.ReleaseDetached();
}

const Backing* Node::FindBacking(u32 layer) const {
  const auto it = std::ranges::find_if(
      backings_, [&](const Backing& backing) { return backing.layer == layer; });
  return it == backings_.end() ? nullptr : &*it;
}

Result<Backing> Node::EnsureWriteBacking() {
  const u32 write = provider_->GetWriteLayer();
  if (write == Provider::kNoLayer) {
    return Err<Backing>(
        BuildError(FileSystemError::kAccessDenied,
                   std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  if (const Backing* existing = FindBacking(write)) {
    return *existing;
  }
  if (!parent_) {
    return Err<Backing>(
        BuildError(FileSystemError::kAccessDenied,
                   std::format("the root of '{}' has no write layer", info_.absolute_path)));
  }
  REX_TRY(Backing parent_backing, parent_->EnsureWriteBacking());
  const std::string path = string::utf8_join_guest_paths(parent_backing.path, info_.name);
  auto created = provider_->GetLayer(write).Create(path, FileAttributes::kDirectory);
  if (!created && CodeOf(created.error()) != FileSystemError::kExists) {
    return Err<Backing>(created.error());
  }
  backings_.insert(backings_.begin(), Backing{write, path});
  ++generation_;
  return backings_.front();
}

Result<Node*> Node::CreateChild(std::string_view name, FileAttributes attributes) {
  std::lock_guard lock(provider_->GetMutex());
  if (IsReadOnly()) {
    return Err<Node*>(BuildError(FileSystemError::kAccessDenied,
                                 std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  if (delete_on_close_) {
    return Err<Node*>(BuildDeletePendingError(info_.absolute_path));
  }
  if (GetChild(name)) {
    return Err<Node*>(BuildError(FileSystemError::kExists,
                                 std::format("'{}\\{}' exists", info_.absolute_path, name)));
  }
  REX_TRY(Backing here, EnsureWriteBacking());
  REX_TRY(LayerEntry entry,
          provider_->GetLayer(here.layer)
              .Create(string::utf8_join_guest_paths(here.path, name), attributes));
  auto child = std::make_unique<Node>(
      *provider_, this, string::utf8_join_guest_paths(info_.path, entry.info.name), entry.info,
      std::vector<Backing>{
          {here.layer, string::utf8_join_guest_paths(here.path, entry.info.name)}});
  return AppendChild(std::move(child));
}

Result<void> Node::DeleteChild(Node& child) {
  std::lock_guard lock(provider_->GetMutex());
  if (IsReadOnly()) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  if (child.parent_ != this) {
    return Err(BuildError(
        FileSystemError::kNotFound,
        std::format("'{}' is not a child of '{}'", child.info_.name, info_.absolute_path)));
  }
  if (child.open_count_ != 0) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is open", child.info_.absolute_path)));
  }
  if (child.HasChildren()) {
    return Err(BuildError(FileSystemError::kDirectoryNotEmpty,
                          std::format("'{}' is not empty", child.info_.absolute_path)));
  }
  const u32 write = provider_->GetWriteLayer();
  if (const Backing* backing = child.FindBacking(write)) {
    REX_TRY_VOID(provider_->GetLayer(backing->layer).Remove(backing->path));
  }
  if (HoldsOutside(child, write)) {
    provider_->AddWhiteout(child.info_.path);
  }
  RemoveChild(child);
  return Ok();
}

Result<void> Node::Delete() {
  if (!parent_) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("the root of '{}' cannot be deleted", info_.absolute_path)));
  }
  return parent_->DeleteChild(*this);
}

Result<void> Node::MoveTo(Node& new_parent, std::string_view name, bool replace_existing) {
  std::lock_guard lock(provider_->GetMutex());
  if (IsReadOnly()) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  if (!parent_) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("the root of '{}' cannot be moved", info_.absolute_path)));
  }
  for (const Node* node = &new_parent; node; node = node->parent_) {
    if (node == this) {
      return Err(BuildError(FileSystemError::kInvalidPath,
                            std::format("'{}' cannot move below itself", info_.absolute_path)));
    }
  }
  if (new_parent.delete_on_close_) {
    return Err(BuildDeletePendingError(new_parent.info_.absolute_path));
  }
  if (std::ranges::any_of(
          children_, [](const std::unique_ptr<Node>& child) { return child->open_count_ != 0; })) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' has an open file below it", info_.absolute_path)));
  }
  Node* existing = provider_->Resolve(string::utf8_join_guest_paths(new_parent.info_.path, name));
  if (existing == this) {
    existing = nullptr;
  }
  if (existing) {
    if (!replace_existing) {
      return Err(BuildError(FileSystemError::kExists,
                            std::format("'{}' exists", existing->info_.absolute_path)));
    }
    if (existing->IsDirectory() || existing->open_count_ != 0) {
      return Err(BuildError(FileSystemError::kAccessDenied,
                            std::format("'{}' cannot be replaced", existing->info_.absolute_path)));
    }
  }
  const u32 write = provider_->GetWriteLayer();
  const bool held_outside = HoldsOutside(*this, write);
  const bool existing_outside = existing && HoldsOutside(*existing, write);
  const std::string old_path = info_.path;
  const std::string existing_path = existing ? existing->info_.path : std::string();
  REX_TRY(const u64 copied, provider_->CopyUpTree(*this));
  if (copied != 0) {
    REXFS_INFO("renaming '{}' copied {} bytes into the write layer", info_.absolute_path, copied);
  }
  REX_TRY(Backing from, EnsureWriteBacking());
  REX_TRY(Backing target_parent, new_parent.EnsureWriteBacking());
  REX_TRY_VOID(provider_->GetLayer(write).Move(
      from.path, string::utf8_join_guest_paths(target_parent.path, name), existing != nullptr));
  if (held_outside) {
    provider_->AddWhiteout(old_path);
  }
  if (existing_outside) {
    provider_->AddWhiteout(existing_path);
  }
  if (existing) {
    new_parent.RemoveChild(*existing);
  }

  if (&new_parent != parent_) {
    auto& siblings = parent_->children_;
    const auto it = std::ranges::find_if(
        siblings, [&](const std::unique_ptr<Node>& entry) { return entry.get() == this; });
    std::unique_ptr<Node> self = std::move(*it);
    siblings.erase(it);
    for (Node* node = parent_; node; node = node->parent_) {
      node->open_count_ -= open_count_;
    }
    parent_ = &new_parent;
    for (Node* node = parent_; node; node = node->parent_) {
      node->open_count_ += open_count_;
    }
    new_parent.AppendChild(std::move(self));
  }
  info_.name = std::string(name);

  std::vector<Node*> pending{this};
  while (!pending.empty()) {
    Node* node = pending.back();
    pending.pop_back();
    node->info_.path = string::utf8_join_guest_paths(node->parent_->info_.path, node->info_.name);
    node->info_.absolute_path =
        string::utf8_join_guest_paths(provider_->GetMountPath(), node->info_.path);
    node->backings_ = {Backing{
        write,
        string::utf8_join_guest_paths(node->parent_->FindBacking(write)->path, node->info_.name)}};
    ++node->generation_;
    for (const std::unique_ptr<Node>& child : node->children_) {
      pending.push_back(child.get());
    }
  }
  return Ok();
}

Result<void> Node::Truncate() {
  std::lock_guard lock(provider_->GetMutex());
  if (IsReadOnly() || IsDirectory()) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("cannot truncate '{}'", info_.absolute_path)));
  }
  const u32 write = provider_->GetWriteLayer();
  const Backing top = backings_.front();
  if (top.layer == write) {
    REX_TRY_VOID(provider_->GetLayer(write).Truncate(top.path));
  } else {
    if (FindBacking(write)) {
      return Err(BuildError(
          FileSystemError::kAccessDenied,
          std::format("'{}' is held by a layer above the write layer", info_.absolute_path)));
    }
    REX_TRY(Backing parent_backing, parent_->EnsureWriteBacking());
    const std::string path = string::utf8_join_guest_paths(parent_backing.path, info_.name);
    REX_TRY(LayerEntry created, provider_->GetLayer(write).Create(path, FileAttributes::kNormal));
    (void)created;
    backings_.insert(backings_.begin(), Backing{write, path});
    info_.attributes &= ~FileAttributes::kReadOnly;
    ++generation_;
  }
  info_.size = 0;
  info_.allocation_size = 0;
  return Ok();
}

void Node::Refresh() {
  std::lock_guard lock(provider_->GetMutex());
  const Backing& top = backings_.front();
  Layer& layer = provider_->GetLayer(top.layer);
  if (!layer.CanChange()) {
    return;
  }
  const auto entry = layer.GetEntry(top.path);
  if (!entry || HasFlags(entry->info.attributes, FileAttributes::kDirectory)) {
    return;
  }
  info_.size = entry->info.size;
  info_.allocation_size = entry->info.allocation_size;
}

bool Node::HasChildVanished(Node& child) {
  std::lock_guard lock(provider_->GetMutex());
  bool top_changed = false;
  for (size_t index = 0; index < child.backings_.size();) {
    const Backing& backing = child.backings_[index];
    Layer& layer = provider_->GetLayer(backing.layer);
    if (layer.CanChange()) {
      const auto entry = layer.GetEntry(backing.path);
      if (!entry && CodeOf(entry.error()) == FileSystemError::kNotFound) {
        top_changed = top_changed || index == 0;
        child.backings_.erase(child.backings_.begin() + static_cast<std::ptrdiff_t>(index));
        continue;
      }
    }
    ++index;
  }
  if (child.backings_.empty()) {
    return true;
  }
  if (top_changed) {
    ++child.generation_;
    const Backing& top = child.backings_.front();
    if (const auto entry = provider_->GetLayer(top.layer).GetEntry(top.path)) {
      child.info_.attributes = entry->info.attributes;
      CopySizeAndTimes(entry->info, child.info_);
    }
  }
  return false;
}

Result<std::unique_ptr<NodeStream>> Node::OpenBacking(Access access, u32* generation) {
  Backing top;
  {
    std::lock_guard lock(provider_->GetMutex());
    top = backings_.front();
    if (generation) {
      *generation = generation_;
    }
  }
  Layer& layer = provider_->GetLayer(top.layer);
  if (!layer.IsWritable()) {
    access &=
        ~(Access::kWriteAccess | Access::kWriteData | Access::kAppendData | Access::kAllAccess);
  }
  REX_TRY(std::unique_ptr<NodeStream> stream, layer.Open(top.path, access));
  if (const std::optional<u64> size = stream->GetSize()) {
    std::lock_guard lock(provider_->GetMutex());
    info_.size = *size;
    info_.allocation_size = RoundUpNonZero(*size, u64{kBytesPerSector});
  }
  return stream;
}

Result<std::unique_ptr<NodeStream>> Node::Open(Access access) {
  u32 generation = 0;
  REX_TRY(std::unique_ptr<NodeStream> stream, OpenBacking(access, &generation));
  if (provider_->HasWriteOverlay()) {
    return std::unique_ptr<NodeStream>(
        std::make_unique<LayeredStream>(*this, access, std::move(stream), generation));
  }
  stream->SetNode(this);
  return stream;
}

Result<void> Node::SetAttributes(FileAttributes attributes) {
  if (IsReadOnly()) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  std::lock_guard lock(provider_->GetMutex());
  info_.attributes = attributes;
  return Ok();
}

Result<void> Node::SetTimes(const FileTimes& times) {
  if (IsReadOnly()) {
    return Err(BuildError(FileSystemError::kAccessDenied,
                          std::format("'{}' is on a read only mount", info_.absolute_path)));
  }
  std::lock_guard lock(provider_->GetMutex());
  info_.create_time = times.create.value_or(info_.create_time);
  info_.access_time = times.access.value_or(info_.access_time);
  info_.write_time = times.write.value_or(info_.write_time);
  return Ok();
}

void Node::SetSize(u64 size) {
  std::lock_guard lock(provider_->GetMutex());
  info_.size = size;
  info_.allocation_size = RoundUpNonZero(size, u64{kBytesPerSector});
}

void Node::GrowSize(u64 size) {
  std::lock_guard lock(provider_->GetMutex());
  if (size <= info_.size) {
    return;
  }
  info_.size = size;
  info_.allocation_size = RoundUpNonZero(size, u64{kBytesPerSector});
}

}  // namespace rex::filesystem
