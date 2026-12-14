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

#include <memory>

#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/vulkan/sample_locations.h"

namespace draw_state = rex::gpu::draw_state;
using rex::f32;
using rex::u32;
using rex::gpu::vulkan::GetCenterSampleLocations;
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

REX_TEST_CASE("Vulkan center sample locations put every host sample at the pixel center",
              "[gpu][vulkan][sample_positions][msaa_enable]") {
  Properties properties = SupportingProperties();
  properties.variableSampleLocations = true;
  for (const u32 host_sample_count : {2u, 4u}) {
    CAPTURE(host_sample_count);
    VkSampleLocationEXT locations[4] = {};
    REQUIRE(GetCenterSampleLocations(properties, host_sample_count, locations) ==
            host_sample_count);
    for (u32 i = 0; i < host_sample_count; ++i) {
      CAPTURE(i);
      CHECK(locations[i].x == 0.5f);
      CHECK(locations[i].y == 0.5f);
    }
    const VkSampleLocationsInfoEXT info = MakeSampleLocationsInfo(locations, host_sample_count);
    CHECK(static_cast<u32>(info.sampleLocationsPerPixel) == host_sample_count);
    CHECK(info.sampleLocationsCount == host_sample_count);
  }
}

REX_TEST_CASE("Vulkan center sample locations need variable sample locations",
              "[gpu][vulkan][sample_positions][msaa_enable]") {
  VkSampleLocationEXT locations[4] = {};
  // Pipelines of a subpass mix them with the MSAA locations.
  CHECK(GetCenterSampleLocations(SupportingProperties(), 4, locations) == 0);
  CHECK(GetCenterSampleLocations(Properties(), 4, locations) == 0);

  Properties variable = SupportingProperties();
  variable.variableSampleLocations = true;
  Properties no_2x = variable;
  no_2x.sampleLocationSampleCounts = VK_SAMPLE_COUNT_4_BIT;
  CHECK(GetCenterSampleLocations(no_2x, 2, locations) == 0);
  CHECK(GetCenterSampleLocations(no_2x, 4, locations) == 4);

  // The checks of the Xenos locations apply too.
  Properties coarse = variable;
  coarse.sampleLocationSubPixelBits = 1;
  CHECK(GetCenterSampleLocations(coarse, 4, locations) == 0);
  Properties low = variable;
  low.sampleLocationCoordinateRange[1] = 0.4375f;
  CHECK(GetCenterSampleLocations(low, 4, locations) == 0);
}

namespace {

bool SamplesAtPixelCenter(bool msaa_enable, MSAASamples msaa_samples) {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode_cntl{};
  mode_cntl.msaa_enable = msaa_enable;
  (*regs)[rex::xenos::reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode_cntl.value;
  return draw_state::AreSamplesAtPixelCenter(*regs, msaa_samples);
}

}  // namespace

REX_TEST_CASE("Draws that clear msaa_enable into MSAA targets take the pixel center",
              "[gpu][vulkan][sample_positions][msaa_enable]") {
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode_cntl{};
  mode_cntl.msaa_enable = 1;
  CHECK(mode_cntl.value == UINT32_C(1) << 15);
  CHECK(SamplesAtPixelCenter(false, MSAASamples::k2X));
  CHECK(SamplesAtPixelCenter(false, MSAASamples::k4X));
  CHECK_FALSE(SamplesAtPixelCenter(true, MSAASamples::k2X));
  CHECK_FALSE(SamplesAtPixelCenter(true, MSAASamples::k4X));
  // A single sample is at the center either way.
  CHECK_FALSE(SamplesAtPixelCenter(false, MSAASamples::k1X));
}
