/**
 * @file        filesystem/container_layer.h
 * @brief       STFS, SVOD and GDFX containers as a read only layer
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     Derived from Xenia's xenia/vfs/devices/stfs_container_device.h and
 *              disc_image_device.h (Ben Vanik, 2020).
 */

#pragma once

#include <memory>
#include <string_view>
#include <vector>

#include "filesystem/container.h"
#include "filesystem/layer.h"

namespace rex::filesystem {

/** Serves a container image read only. */
class ContainerLayer final : public Layer {
 public:
  explicit ContainerLayer(Container container);

  /** Returns the volume information, named STFS for a package and GDFX for a disc image. */
  [[nodiscard]] VolumeInfo GetVolume() const override;
  [[nodiscard]] Result<LayerEntry> GetEntry(std::string_view path) override;
  [[nodiscard]] Result<std::vector<LayerEntry>> List(std::string_view path) override;
  [[nodiscard]] Result<std::unique_ptr<NodeStream>> Open(std::string_view path,
                                                         Access access) override;

  [[nodiscard]] const Container& GetContainer() const { return *container_; }

 private:
  std::shared_ptr<const Container> container_;
};

}  // namespace rex::filesystem
