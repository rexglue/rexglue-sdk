/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "xenos/shader/interpreter.h"
#include "xenos/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/register.h>
#include <rex/memory.h>
#include <rex/guest.h>

namespace rex::gpu {

class SharedMemory;

class DrawExtentEstimator {
 public:
  /** A rectangle of guest pixels. */
  struct PixelRectangle {
    u32 x;
    u32 y;
    u32 width;
    u32 height;
  };

  DrawExtentEstimator(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                      IPhysicalMemory& memory)
      : register_file_(register_file),
        settings_(settings),
        physical_memory_(memory),
        shader_interpreter_(register_file, memory) {}

  /**
   * Returns the maximum Y in pixels covered by the vertices of the current draw. The bound is
   * exclusive, 0 without indices and 8192 when not estimable.
   *
   * @param vertex_shader Vertex shader with analyzed ucode.
   */
  u32 EstimateVertexMaxY(const Shader& vertex_shader);

  /**
   * Returns the maximum Y in pixels of the EDRAM extent involved in the draw.
   *
   * @param try_to_estimate_vertex_max_y True to allow processing vertices on the CPU.
   * @param vertex_shader Vertex shader with analyzed ucode.
   */
  u32 EstimateMaxY(bool try_to_estimate_vertex_max_y, const Shader& vertex_shader);

  /**
   * Returns the pixels the current draw covers in full on the host, rounded inward and limited by
   * the viewport and the scissors. Nothing unless the draw is an unclipped axis aligned rectangle
   * list of one rectangle whose vertices the CPU reads as the host does.
   *
   * @param vertex_shader Vertex shader with analyzed ucode.
   * @param resolution_scaled True when a draw resolution scale above 1 is in use.
   * @param shared_memory Shared memory holding the vertices and indices of the draw.
   */
  std::optional<PixelRectangle> EstimateCoveredRectangle(const Shader& vertex_shader,
                                                         bool resolution_scaled,
                                                         const SharedMemory& shared_memory);

 private:
  class PositionExportSink : public ShaderInterpreter::ExportSink {
   public:
    void Export(xenos::ucode::ExportRegister export_register, const f32* value,
                u32 value_mask) override;

    void Reset() {
      for (std::optional<f32>& component : position_) {
        component.reset();
      }
      point_size_.reset();
      vertex_kill_.reset();
    }

    const std::optional<f32>& GetPositionX() const { return position_[0]; }
    const std::optional<f32>& GetPositionY() const { return position_[1]; }
    const std::optional<f32>& GetPositionZ() const { return position_[2]; }
    const std::optional<f32>& GetPositionW() const { return position_[3]; }
    const std::optional<f32>& GetPointSize() const { return point_size_; }
    const std::optional<u32>& GetVertexKill() const { return vertex_kill_; }

   private:
    std::optional<f32> position_[4];
    std::optional<f32> point_size_;
    std::optional<u32> vertex_kill_;
  };

  const xenos::RegisterFile& register_file_;
  const XenosSettings& settings_;
  IPhysicalMemory& physical_memory_;

  ShaderInterpreter shader_interpreter_;

  /** One bit per 24-bit vertex index, allocated on first use. */
  std::vector<u64> executed_index_bits_;
  /** Indices with a set bit, to clear after the draw. */
  std::vector<u32> executed_indices_;
};

}  // namespace rex::gpu
