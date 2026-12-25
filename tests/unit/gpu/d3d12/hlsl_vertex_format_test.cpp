/**
 * @file        tests/unit/gpu/d3d12/hlsl_vertex_format_test.cpp
 * @brief       The host vertex formats of a shader binding layout against the format headers of
 * both hosts
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <set>

#include <dxgiformat.h>
#include <vulkan/vulkan_core.h>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "shadergen/shader_binding_layout.h"

using rex::u32;
using rex::xenos::VertexFormat;
using rex::xenos::VertexInputBinding;

REX_TEST_CASE(
    "The host vertex formats of the layout are the enumerators of dxgiformat.h and vulkan_core.h",
    "[gpu][hlsl]") {
  struct Row {
    VertexFormat format;
    bool is_signed;
    DXGI_FORMAT dxgi;
    VkFormat vulkan;
  };
  // A packed element is one 32 bit unsigned integer.
  const Row rows[] = {
      {VertexFormat::k_8_8_8_8, false, DXGI_FORMAT_R8G8B8A8_UINT, VK_FORMAT_R8G8B8A8_UINT},
      {VertexFormat::k_8_8_8_8, true, DXGI_FORMAT_R8G8B8A8_SINT, VK_FORMAT_R8G8B8A8_SINT},
      {VertexFormat::k_2_10_10_10, false, DXGI_FORMAT_R10G10B10A2_UINT,
       VK_FORMAT_A2B10G10R10_UINT_PACK32},
      {VertexFormat::k_2_10_10_10, true, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_10_11_11, false, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_10_11_11, true, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_11_11_10, false, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_11_11_10, true, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_16_16, false, DXGI_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_UINT},
      {VertexFormat::k_16_16, true, DXGI_FORMAT_R16G16_SINT, VK_FORMAT_R16G16_SINT},
      {VertexFormat::k_16_16_16_16, false, DXGI_FORMAT_R16G16B16A16_UINT,
       VK_FORMAT_R16G16B16A16_UINT},
      {VertexFormat::k_16_16_16_16, true, DXGI_FORMAT_R16G16B16A16_SINT,
       VK_FORMAT_R16G16B16A16_SINT},
      {VertexFormat::k_16_16_FLOAT, false, DXGI_FORMAT_R16G16_UINT, VK_FORMAT_R16G16_UINT},
      {VertexFormat::k_16_16_16_16_FLOAT, false, DXGI_FORMAT_R16G16B16A16_UINT,
       VK_FORMAT_R16G16B16A16_UINT},
      {VertexFormat::k_32, false, DXGI_FORMAT_R32_UINT, VK_FORMAT_R32_UINT},
      {VertexFormat::k_32, true, DXGI_FORMAT_R32_SINT, VK_FORMAT_R32_SINT},
      {VertexFormat::k_32_32, false, DXGI_FORMAT_R32G32_UINT, VK_FORMAT_R32G32_UINT},
      {VertexFormat::k_32_32, true, DXGI_FORMAT_R32G32_SINT, VK_FORMAT_R32G32_SINT},
      {VertexFormat::k_32_32_32_32, false, DXGI_FORMAT_R32G32B32A32_UINT,
       VK_FORMAT_R32G32B32A32_UINT},
      {VertexFormat::k_32_32_32_32, true, DXGI_FORMAT_R32G32B32A32_SINT,
       VK_FORMAT_R32G32B32A32_SINT},
      {VertexFormat::k_32_FLOAT, false, DXGI_FORMAT_R32_FLOAT, VK_FORMAT_R32_SFLOAT},
      {VertexFormat::k_32_32_FLOAT, false, DXGI_FORMAT_R32G32_FLOAT, VK_FORMAT_R32G32_SFLOAT},
      {VertexFormat::k_32_32_32_FLOAT, false, DXGI_FORMAT_R32G32B32_FLOAT,
       VK_FORMAT_R32G32B32_SFLOAT},
      {VertexFormat::k_32_32_32_32_FLOAT, false, DXGI_FORMAT_R32G32B32A32_FLOAT,
       VK_FORMAT_R32G32B32A32_SFLOAT},
  };
  std::set<u32> dxgi_formats;
  std::set<u32> vulkan_formats;
  for (const Row& row : rows) {
    VertexInputBinding entry;
    entry.format = row.format;
    entry.is_signed = row.is_signed;
    const bool is_float =
        rex::xenos::GetVertexInputClass(entry) == rex::xenos::VertexInputClass::kFloat;
    for (const bool is_integer : {false, true}) {
      if (is_float && is_integer) {
        continue;
      }
      entry.is_integer = is_integer;
      CAPTURE(rex::xenos::GetVertexFormatName(row.format), row.is_signed, is_integer);
      CHECK(rex::xenos::GetVertexInputDXGIFormat(entry) == static_cast<u32>(row.dxgi));
      CHECK(rex::xenos::GetVertexInputVulkanFormat(entry) == static_cast<u32>(row.vulkan));
      dxgi_formats.insert(rex::xenos::GetVertexInputDXGIFormat(entry));
      vulkan_formats.insert(rex::xenos::GetVertexInputVulkanFormat(entry));
    }
  }
  CHECK(dxgi_formats.size() == 17);
  CHECK(vulkan_formats.size() == 17);
}
