#include "filesystem/node_file.h"

#include <format>
#include <mutex>
#include <shared_mutex>

#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/filesystem/directory.h>

#include "filesystem/provider.h"

namespace rex::filesystem {

NodeFile::NodeFile(Node& node, Access access, ShareAccess share, std::unique_ptr<NodeStream> stream)
    : provider_(node.GetProvider().shared_from_this()),
      node_(&node),
      access_(access),
      share_(share),
      stream_(std::move(stream)) {
  node_->AddOpen();
  node_->AddShare(access_, share_);
}

NodeFile::~NodeFile() {
  stream_.reset();
  node_->RemoveShare(access_, share_);
  node_->ReleaseOpen();
}

FileInfo NodeFile::GetInfo() const {
  const std::shared_lock operation(*provider_);
  return node_->GetInfo();
}

void NodeFile::Refresh() {
  const std::shared_lock operation(*provider_);
  node_->Refresh();
}

VolumeInfo NodeFile::GetVolume() const {
  const std::shared_lock operation(*provider_);
  return node_->GetProvider().GetVolume();
}

Result<size_t> NodeFile::Read(std::span<u8> buffer, u64 offset) {
  const std::shared_lock operation(*provider_);
  return stream_->Read(buffer, offset);
}

Result<size_t> NodeFile::Write(std::span<const u8> buffer, u64 offset) {
  const std::shared_lock operation(*provider_);
  return stream_->Write(buffer, offset);
}

Result<void> NodeFile::SetLength(u64 length) {
  const std::shared_lock operation(*provider_);
  return stream_->SetLength(length);
}

Result<void> NodeFile::Flush() {
  const std::shared_lock operation(*provider_);
  return stream_->Flush();
}

Result<void> NodeFile::SetAttributes(FileAttributes attributes) {
  const std::shared_lock operation(*provider_);
  return node_->SetAttributes(attributes);
}

Result<void> NodeFile::SetTimes(const FileTimes& times) {
  const std::shared_lock operation(*provider_);
  return node_->SetTimes(times);
}

Result<void> NodeFile::SetDeleteOnClose(bool delete_on_close) {
  const std::shared_lock operation(*provider_);
  return node_->SetDeleteOnClose(delete_on_close);
}

Result<std::unique_ptr<IDirectoryIterator>> NodeFile::List(std::string_view pattern) {
  const std::shared_lock operation(*provider_);
  if (!node_->IsDirectory()) {
    return Err<std::unique_ptr<IDirectoryIterator>>(
        BuildError(FileSystemError::kNotDirectory,
                   std::format("'{}' is not a directory", node_->GetAbsolutePath())));
  }
  return std::unique_ptr<IDirectoryIterator>(std::make_unique<NodeDirectory>(*node_, pattern));
}

Result<std::span<const u8>> NodeFile::GetBytes() {
  const std::shared_lock operation(*provider_);
  return stream_->GetBytes();
}

NodeDirectory::NodeDirectory(Node& node, std::string_view pattern)
    : provider_(node.GetProvider().shared_from_this()), node_(&node), matcher_(pattern) {
  node_->AddOpen();
}

NodeDirectory::~NodeDirectory() {
  node_->ReleaseOpen();
}

std::optional<FileInfo> NodeDirectory::Next() {
  const std::shared_lock operation(*provider_);
  const std::lock_guard tree(provider_->GetMutex());
  Node* child = node_->IterateChildren(matcher_, &sequence_, &position_);
  if (!child) {
    return std::nullopt;
  }
  return child->GetInfo();
}

}  // namespace rex::filesystem
