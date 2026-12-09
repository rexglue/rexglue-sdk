/**
 * @file        tests/unit/gpu/vulkan_sample_locations_test.cpp
 * @brief       Xenos MSAA sample locations for VK_EXT_sample_locations and device support checks.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/vulkan/sample_locations.h"

namespace draw_state = rex::gpu::draw_state;
using rex::f32;
using rex::u32;
using rex::gpu::vulkan::GetXenosSampleLocations;
using rex::gpu::vulkan::MakeSampleLocationsInfo;
using rex::xenos::MSAASamples;
using Properties = rex::gpu::vulkan::VulkanDevice::Properties;

namespace {

/** The minimum VK_EXT_sample_locations limits for 2x and 4x. */
Properties SupportingProperties() {
  Properties properties;
  properties.sampleLocationSampleCounts = VK_SAMPLE_COUNT_2_BIT | VK_SAMPLE_COUNT_4_BIT;
  properties.maxSampleLocationGridSize = {1, 1};
  properties.sampleLocationCoordinateRange[0] = 0.0f;
  properties.sampleLocationCoordinateRange[1] = 0.9375f;
  properties.sampleLocationSubPixelBits = 4;
  properties.variableSampleLocations = false;
  return properties;
}

}  // namespace

REX_TEST_CASE("Vulkan Xenos sample locations follow the host render target samples",
              "[gpu][vulkan][sample_positions]") {
  const Properties properties = SupportingProperties();
  struct Case {
    MSAASamples msaa_samples;
    bool native_2x;
    u32 host_sample_count;
  };
  const Case cases[] = {{MSAASamples::k2X, true, 2},
                        {MSAASamples::k2X, false, 4},
                        {MSAASamples::k4X, true, 4},
                        {MSAASamples::k4X, false, 4}};
  for (const Case& test : cases) {
    CAPTURE(static_cast<u32>(test.msaa_samples), test.native_2x);
    VkSampleLocationEXT locations[4] = {};
    REQUIRE(GetXenosSampleLocations(properties, test.msaa_samples, test.native_2x, locations) ==
            test.host_sample_count);
    rex::i8 positions[4][2] = {};
    REQUIRE(draw_state::GetHostRenderTargetXenosSamplePositions(
                test.msaa_samples, test.native_2x, positions) == test.host_sample_count);
    for (u32 i = 0; i < test.host_sample_count; ++i) {
      CAPTURE(i);
      // Vulkan locations are from the top left corner, Xenos positions from the center.
      CHECK(locations[i].x == 0.5f + static_cast<f32>(positions[i][0]) / 16.0f);
      CHECK(locations[i].y == 0.5f + static_cast<f32>(positions[i][1]) / 16.0f);
      CHECK(locations[i].x > 0.0f);
      CHECK(locations[i].x < 1.0f);
      CHECK(locations[i].y > 0.0f);
      CHECK(locations[i].y < 1.0f);
    }

    const VkSampleLocationsInfoEXT info =
        MakeSampleLocationsInfo(locations, test.host_sample_count);
    CHECK(info.sType == VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT);
    CHECK(info.pNext == nullptr);
    CHECK(static_cast<u32>(info.sampleLocationsPerPixel) == test.host_sample_count);
    CHECK(info.sampleLocationGridSize.width == 1);
    CHECK(info.sampleLocationGridSize.height == 1);
    CHECK(info.sampleLocationsCount == test.host_sample_count);
    CHECK(info.pSampleLocations == locations);
  }
}

REX_TEST_CASE("Vulkan 4x Xenos sample 0 is above and left of the pixel center",
              "[gpu][vulkan][sample_positions]") {
  VkSampleLocationEXT locations[4] = {};
  REQUIRE(GetXenosSampleLocations(SupportingProperties(), MSAASamples::k4X, true, locations) == 4);
  CHECK(locations[0].x == 0.375f);
  CHECK(locations[0].y == 0.375f);
  // Native 2x host sample 1 is guest sample 0, left of and below the center.
  REQUIRE(GetXenosSampleLocations(SupportingProperties(), MSAASamples::k2X, true, locations) == 2);
  CHECK(locations[1].x == 0.25f);
  CHECK(locations[1].y == 0.75f);
}

REX_TEST_CASE("Vulkan Xenos sample locations need device support for the exact locations",
              "[gpu][vulkan][sample_positions]") {
  VkSampleLocationEXT locations[4] = {};
  CHECK(GetXenosSampleLocations(SupportingProperties(), MSAASamples::k1X, true, locations) == 0);
  CHECK(GetXenosSampleLocations(Properties(), MSAASamples::k4X, true, locations) == 0);

  Properties no_2x = SupportingProperties();
  no_2x.sampleLocationSampleCounts = VK_SAMPLE_COUNT_4_BIT;
  CHECK(GetXenosSampleLocations(no_2x, MSAASamples::k2X, true, locations) == 0);
  // Without native 2x, 2x uses 4 host samples.
  CHECK(GetXenosSampleLocations(no_2x, MSAASamples::k2X, false, locations) == 4);
  CHECK(GetXenosSampleLocations(no_2x, MSAASamples::k4X, true, locations) == 4);

  Properties coarse = SupportingProperties();
  coarse.sampleLocationSubPixelBits = 3;
  CHECK(GetXenosSampleLocations(coarse, MSAASamples::k4X, true, locations) == 0);

  Properties no_grid = SupportingProperties();
  no_grid.maxSampleLocationGridSize = {0, 0};
  CHECK(GetXenosSampleLocations(no_grid, MSAASamples::k4X, true, locations) == 0);

  // 4x reaches 0.125 and 0.875, 2x only 0.25 and 0.75.
  Properties narrow = SupportingProperties();
  narrow.sampleLocationCoordinateRange[0] = 0.25f;
  narrow.sampleLocationCoordinateRange[1] = 0.75f;
  CHECK(GetXenosSampleLocations(narrow, MSAASamples::k4X, true, locations) == 0);
  CHECK(GetXenosSampleLocations(narrow, MSAASamples::k2X, true, locations) == 2);
}
