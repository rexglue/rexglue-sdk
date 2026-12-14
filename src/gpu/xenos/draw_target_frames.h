/**
 * @file        gpu/xenos/draw_target_frames.h
 * @brief       Which draws wait for a pipeline still being created instead of being skipped.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <unordered_map>
#include <utility>

#include <rex/types.h>

namespace rex::gpu {

/** Why a draw waits for its pipeline instead of being skipped while the pipeline is created. */
enum class PendingPipelineWait : u8 {
  /** Skipping is fine, a later frame draws the pass again. */
  kNone,
  /** The render target is at most kSmallDrawTargetPitchTiles wide. */
  kSmallTarget,
  /** The render target was not drawn in the kRecurringDrawTargetFrames frames before. */
  kNotDrawnRecently,
};

/** Frames before the current one in which a render target drawn every frame was drawn. */
inline constexpr u64 kRecurringDrawTargetFrames = 4;
/** Widest render target, in 32bpp EDRAM tiles (160 pixels without MSAA), counted as small. */
inline constexpr u32 kSmallDrawTargetPitchTiles = 2;

/**
 * The frame each render target was last drawn in and the one before it, 0 for never.
 *
 * @tparam Key Render target key.
 * @tparam Hasher Hash of Key.
 */
template <typename Key, typename Hasher>
class DrawTargetFrames {
 public:
  /** Render targets kept before the first pruning. */
  static constexpr size_t kMinPruneSize = 256;

  /**
   * Records a draw into a render target.
   *
   * @param key The render target.
   * @param frame The current frame, from 1.
   * @return Whether the render target was also drawn in one of the kRecurringDrawTargetFrames
   *         frames before.
   */
  bool Track(const Key& key, u64 frame) {
    if (frames_.size() >= prune_size_) {
      Prune(frame);
      prune_size_ = std::max(kMinPruneSize, 2 * frames_.size());
    }
    std::pair<u64, u64>& frames = frames_[key];
    if (frames.first != frame) {
      frames.second = frames.first;
      frames.first = frame;
    }
    return frames.second && frame - frames.second <= kRecurringDrawTargetFrames;
  }

  /** Number of render targets kept. */
  size_t GetSize() const { return frames_.size(); }

 private:
  /** Forgets render targets last drawn too long ago to be recurring when drawn again. */
  void Prune(u64 frame) {
    std::erase_if(frames_, [frame](const auto& entry) {
      return frame - entry.second.first > kRecurringDrawTargetFrames;
    });
  }

  std::unordered_map<Key, std::pair<u64, u64>, Hasher> frames_;
  size_t prune_size_ = kMinPruneSize;
};

/**
 * Why a draw waits for its pipeline. A skipped draw is redone only in a pass drawn every frame: a
 * one-off render to a texture, or generated data in a small render target kept past the frame,
 * keeps the missing output.
 *
 * @param has_target Whether the draw has a render target.
 * @param recurring From DrawTargetFrames::Track for the render target.
 * @param pitch_tiles_at_32bpp Pitch of the render target in 32bpp EDRAM tiles.
 */
constexpr PendingPipelineWait GetPendingPipelineWait(bool has_target, bool recurring,
                                                     u32 pitch_tiles_at_32bpp) {
  if (!has_target) {
    return PendingPipelineWait::kNone;
  }
  if (pitch_tiles_at_32bpp <= kSmallDrawTargetPitchTiles) {
    return PendingPipelineWait::kSmallTarget;
  }
  if (!recurring) {
    return PendingPipelineWait::kNotDrawnRecently;
  }
  return PendingPipelineWait::kNone;
}

}  // namespace rex::gpu
