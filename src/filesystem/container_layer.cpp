#include "filesystem/container_layer.h"

#include <format>

#include <rex/types.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_open.h>
#include <rex/result.h>
#include <rex/math.h>

namespace rex::filesystem {

namespace {

constexpr u32 kPackageSectorsPerUnit = 8;

class ContainerStream final : public NodeStream {
 public:
  ContainerStream(std::shared_ptr<const Container> container, const ContainerNode& node)
      : container_(std::move(container)), source_(node) {}

  [[nodiscard]] Result<size_t> Read(std::span<u8> buffer, u64 offset) override {
    return container_->Read(source_, offset, buffer);
  }

  [[nodiscard]] Result<std::span<const u8>> GetBytes() override {
    const std::span<const u8> bytes = container_->GetBytes(source_);
    if (bytes.empty() && source_.info.size != 0) {
      return Err<std::span<const u8>>(BuildError(
          FileSystemError::kUnsupported, std::format("'{}' is not 1 extent", source_.info.name)));
    }
    return bytes;
  }

 private:
  std::shared_ptr<const Container> container_;
  const ContainerNode& source_;
};

LayerEntry MakeEntry(const ContainerNode& node) {
  LayerEntry entry;
  entry.info = node.info;
  return entry;
}

}  // namespace

ContainerLayer::ContainerLayer(Container container)
    : container_(std::make_shared<const Container>(std::move(container))) {}

VolumeInfo ContainerLayer::GetVolume() const {
  if (container_->GetType() == ContainerType::kGDFX) {
    return {"GDFX",
            0,
            255,
            static_cast<u32>(container_->GetTotalSize() / kBytesPerSector),
            0,
            1,
            kBytesPerSector};
  }
  const XContentPackageHeader& header = *container_->GetHeader();
  const auto& metadata = header.metadata;
  u32 total_units = 0;
  u32 available_units = 0;
  if (container_->GetType() == ContainerType::kSTFS) {
    const auto& descriptor = metadata.volume_descriptor.stfs;
    const u32 total_blocks = memory::load<be_u32>(&descriptor.total_block_count);
    const u32 free_blocks = memory::load<be_u32>(&descriptor.free_block_count);
    total_units = total_blocks;
    if (!descriptor.flags.bits.read_only_format) {
      available_units = kSTFSMaxBlocks - (total_blocks - free_blocks);
    }
  } else {
    const u32 header_size = memory::load<be_u32>(&header.header.header_size);
    const u64 header_bytes = header_size ? RoundUpNonZero(u64{header_size}, u64{kSTFSBlockSize})
                                         : u64{sizeof(XContentPackageHeader)};
    const u64 data_size = container_->GetTotalSize() - header_bytes;
    total_units = static_cast<u32>(data_size / kPackageSectorsPerUnit / kBytesPerSector);
  }
  return {"STFS", 0, 40, total_units, available_units, kPackageSectorsPerUnit, kBytesPerSector};
}

Result<LayerEntry> ContainerLayer::GetEntry(std::string_view path) {
  const ContainerNode* node = container_->Find(path);
  if (!node) {
    return Err<LayerEntry>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' is not in the container", path)));
  }
  return MakeEntry(*node);
}

Result<std::vector<LayerEntry>> ContainerLayer::List(std::string_view path) {
  const ContainerNode* node = container_->Find(path);
  if (!node) {
    return Err<std::vector<LayerEntry>>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' is not in the container", path)));
  }
  const std::span<const ContainerNode> nodes = container_->GetNodes();
  std::vector<LayerEntry> result;
  result.reserve(node->children.size());
  for (u32 index : node->children) {
    result.push_back(MakeEntry(nodes[index]));
  }
  return result;
}

Result<std::unique_ptr<NodeStream>> ContainerLayer::Open(std::string_view path, Access access) {
  (void)access;
  const ContainerNode* node = container_->Find(path);
  if (!node) {
    return Err<std::unique_ptr<NodeStream>>(
        BuildError(FileSystemError::kNotFound, std::format("'{}' is not in the container", path)));
  }
  return std::unique_ptr<NodeStream>(std::make_unique<ContainerStream>(container_, *node));
}

}  // namespace rex::filesystem
