/**
 * @file        gpu/xd3d/nri.h
 * @brief       NRI, its function tables and the owning pointer of its objects
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <cstddef>
#include <memory>
#include <span>

#include <NRI.h>

#include <Extensions/NRIDeviceCreation.h>
#include <Extensions/NRIHelper.h>
#include <Extensions/NRISwapChain.h>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::gpu::xd3d {

struct NRIFunctions : nri::CoreInterface, nri::HelperInterface, nri::SwapChainInterface {
  [[nodiscard]] Result<void> Load(const nri::Device& device);
  void WriteDescriptors(nri::DescriptorSet* set, u32 first,
                        std::span<const nri::Descriptor* const> views, u32 range = 0) const;
};

NRIFunctions& GetNRI();

/** Gives up the object without destroying it. */
template <typename T, typename D>
void Abandon(std::unique_ptr<T, D>& object) {
  [[maybe_unused]] T* const leaked = object.release();
}

inline nri::TextureBarrierDesc MakeTextureBarrier(nri::Texture* texture,
                                                  const nri::AccessLayoutStage& before,
                                                  const nri::AccessLayoutStage& after) {
  nri::TextureBarrierDesc barrier{};
  barrier.texture = texture;
  barrier.before = before;
  barrier.after = after;
  barrier.mipNum = nri::REMAINING;
  barrier.layerNum = nri::REMAINING;
  barrier.planes = nri::PlaneBits::ALL;
  return barrier;
}

inline nri::ShaderDesc MakeShaderDesc(nri::StageBits stage, std::span<const u8> bytecode,
                                      const char* entry = "main") {
  nri::ShaderDesc shader{};
  shader.stage = stage;
  shader.bytecode = bytecode.data();
  shader.size = bytecode.size();
  shader.entryPointName = entry;
  return shader;
}

template <size_t N>
std::span<const u8> AsBytes(const u32 (&words)[N]) {
  return {reinterpret_cast<const u8*>(words), N * sizeof(u32)};
}

struct NRIDeleter {
  void operator()(nri::Device* object) const;
  void operator()(nri::Buffer* object) const;
  void operator()(nri::CommandAllocator* object) const;
  void operator()(nri::CommandBuffer* object) const;
  void operator()(nri::Descriptor* object) const;
  void operator()(nri::DescriptorPool* object) const;
  void operator()(nri::Fence* object) const;
  void operator()(nri::Pipeline* object) const;
  void operator()(nri::PipelineCache* object) const;
  void operator()(nri::PipelineLayout* object) const;
  void operator()(nri::QueryPool* object) const;
  void operator()(nri::SwapChain* object) const;
  void operator()(nri::Texture* object) const;
};

template <typename T>
using NRIPtr = std::unique_ptr<T, NRIDeleter>;

}  // namespace rex::gpu::xd3d
