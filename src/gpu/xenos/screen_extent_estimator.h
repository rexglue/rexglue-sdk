/**
 * @file        gpu/xenos/screen_extent_estimator.h
 * @brief       Bounds of draws for screen extent reports.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/guest.h>
#include <rex/types.h>
#include <rex/xenos/register.h>

#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/screen_extent.h"

namespace rex::gpu {

/**
 * Bounds the primitives of a draw, never too tightly: by the viewport and, unless RB_BC_CONTROL
 * asks for extents before the surface clip, the scissor, and by the vertices where the vertex
 * shader can run on the CPU.
 */
class ScreenExtentEstimator {
 public:
  ScreenExtentEstimator(const xenos::RegisterFile& register_file, IPhysicalMemory& memory)
      : register_file_(register_file),
        physical_memory_(memory),
        shader_interpreter_(register_file, memory) {}

  /** Returns where the registers let the current draw reach, without its vertices. */
  static ScreenExtentBox GetDrawRegion(const xenos::RegisterFile& regs);

  /**
   * Returns the bounds of the draw the registers describe, empty when it covers nothing.
   *
   * @param vertex_shader The vertex shader, or null when it is not known.
   * @param point_size_by_export_mode gpu.xenos.point_size_by_export_mode.
   * @param vertices_left Vertices that may still be processed, reduced by those this draw needs. A
   *        draw with more is bounded without them.
   */
  ScreenExtentBox Estimate(const Shader* vertex_shader, bool point_size_by_export_mode,
                           u32& vertices_left);

 private:
  /**
   * Adds the vertices of the draw to the box.
   *
   * @return False when some position is not known, or is behind the camera.
   */
  bool IncludeVertices(const Shader& vertex_shader, bool point_size_by_export_mode,
                       ScreenExtentBox& box);

  const xenos::RegisterFile& register_file_;
  IPhysicalMemory& physical_memory_;
  ShaderInterpreter shader_interpreter_;
};

}  // namespace rex::gpu
