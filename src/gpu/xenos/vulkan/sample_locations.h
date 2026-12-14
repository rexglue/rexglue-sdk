/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Moved the Xenos sample location setup out of
 *                                 VulkanRenderTargetCache
 */

#pragma once

#include <initializer_list>

#include <rex/types.h>
#include <rex/xenos/state.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/host/vulkan/vulkan_device.h"

namespace rex::gpu::vulkan {

/**
 * Reports whether the device can program the sample locations exactly with a 1x1 grid.
 *
 * Xenos positions are multiples of 1/16 of a pixel, so 4 sub-pixel bits are needed.
 */
inline bool AreSampleLocationsSupported(const VulkanDevice::Properties& properties,
                                        u32 host_sample_count,
                                        const VkSampleLocationEXT* locations) {
  if (!(properties.sampleLocationSampleCounts &
        static_cast<VkSampleCountFlags>(host_sample_count)) ||
      properties.maxSampleLocationGridSize.width < 1 ||
      properties.maxSampleLocationGridSize.height < 1 ||
      properties.sampleLocationSubPixelBits < 4) {
    return false;
  }
  for (u32 i = 0; i < host_sample_count; ++i) {
    for (const f32 coordinate : {locations[i].x, locations[i].y}) {
      if (coordinate < properties.sampleLocationCoordinateRange[0] ||
          coordinate > properties.sampleLocationCoordinateRange[1]) {
        return false;
      }
    }
  }
  return true;
}

/**
 * Writes the Xenos sample locations of each host render target sample, with 0 to 1 coordinates
 * inside the pixel.
 *
 * @return The host sample count, 0 without MSAA or when the device can't program them.
 */
inline u32 GetXenosSampleLocations(const VulkanDevice::Properties& properties,
                                   xenos::MSAASamples msaa_samples, bool native_2x_msaa,
                                   VkSampleLocationEXT (&locations_out)[4]) {
  i8 positions[4][2] = {};
  const u32 host_sample_count =
      draw_state::GetHostRenderTargetXenosSamplePositions(msaa_samples, native_2x_msaa, positions);
  for (u32 i = 0; i < host_sample_count; ++i) {
    locations_out[i].x = 0.5f + static_cast<f32>(positions[i][0]) * (1.0f / 16.0f);
    locations_out[i].y = 0.5f + static_cast<f32>(positions[i][1]) * (1.0f / 16.0f);
  }
  if (!host_sample_count ||
      !AreSampleLocationsSupported(properties, host_sample_count, locations_out)) {
    return 0;
  }
  return host_sample_count;
}

/**
 * Writes host_sample_count (2 or 4) locations at the pixel center, for draws that clear
 * PA_SU_SC_MODE_CNTL::msaa_enable.
 *
 * @return The host sample count, 0 when the device can't program them or vary them between the
 *         pipelines of a subpass.
 */
inline u32 GetCenterSampleLocations(const VulkanDevice::Properties& properties,
                                    u32 host_sample_count,
                                    VkSampleLocationEXT (&locations_out)[4]) {
  for (u32 i = 0; i < host_sample_count; ++i) {
    locations_out[i].x = 0.5f;
    locations_out[i].y = 0.5f;
  }
  if (!properties.variableSampleLocations ||
      !AreSampleLocationsSupported(properties, host_sample_count, locations_out)) {
    return 0;
  }
  return host_sample_count;
}

/** Sample locations info for one pixel, pointing to the locations, which must stay valid. */
inline VkSampleLocationsInfoEXT MakeSampleLocationsInfo(const VkSampleLocationEXT* locations,
                                                        u32 host_sample_count) {
  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): set before use
  VkSampleLocationsInfoEXT info = {};
  info.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT;
  info.pNext = nullptr;
  info.sampleLocationsPerPixel = static_cast<VkSampleCountFlagBits>(host_sample_count);
  info.sampleLocationGridSize.width = 1;
  info.sampleLocationGridSize.height = 1;
  info.sampleLocationsCount = host_sample_count;
  info.pSampleLocations = locations;
  return info;
}

}  // namespace rex::gpu::vulkan
