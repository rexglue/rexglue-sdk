/**
 * @file        tests/unit/gpu/hlsl_device.h
 * @brief       The device of the platform that runs the shadergen HLSL of the tests
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform.h>

#if REX_PLATFORM_WIN32
#include "hlsl_warp_run.h"
#else
#include "hlsl_vulkan_run.h"
#endif

namespace rex::test {

#if REX_PLATFORM_WIN32
using HLSLDevice = HLSLWARPDevice;
#else
using HLSLDevice = HLSLVulkanDevice;
#endif

}  // namespace rex::test
