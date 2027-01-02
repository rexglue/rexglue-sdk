/**
 * @file        gpu/xd3d/state.cpp
 * @brief       The state the title sets and the state of a draw read from its registers
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <utility>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/xenos/register.h>

#include "gpu/xd3d/device_state.h"
#include "xenos/raster_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kSamplerFetchBits[6] = {0x003FFC00, 0x00000800, 0,
                                      0x7FF80000, 0xFFFFFC03, 0x000001FF};
constexpr u32 kStreamZeroFetchConstant = 17;
constexpr u32 kUnsetStreamStride = 4;

// Keeps the bits of the sampler states. The words are in the byte order of the title.
void WriteTextureFetch(kernel::xd3d::DeviceConstants& constants, u32 slot,
                       const std::array<u32, 6>& header_words) {
  std::array<u32, 6> words = CopyFetchWords(constants.texture_fetch[slot]);
  for (u32 i = 0; i < words.size(); ++i) {
    const u32 sampler_bits = rex::byte_swap(kSamplerFetchBits[i]);
    words[i] = (words[i] & sampler_bits) | (header_words[i] & ~sampler_bits);
  }
  std::memcpy(constants.texture_fetch[slot], words.data(), sizeof(words));
}

u32 GetTitleWidth(const HostTexture& texture) {
  if (texture.title_width != 0) {
    return texture.title_width;
  }
  return static_cast<u32>(std::lround(static_cast<f32>(texture.info.width) / texture.scale_x));
}

u32 GetTitleHeight(const HostTexture& texture) {
  if (texture.title_height != 0) {
    return texture.title_height;
  }
  return static_cast<u32>(std::lround(static_cast<f32>(texture.info.height) / texture.scale_y));
}

u32 ClampExtent(u32 start, u32 extent, u32 limit) {
  if (static_cast<i32>(extent) <= 0 || start >= limit) {
    return 0;
  }
  return std::min(extent, limit - start);
}

DrawCallState::HostViewport MakeHostViewport(const kernel::xd3d::Viewport& title,
                                             const kernel::xd3d::Rect* scissor, bool transform,
                                             const HostTexture& target) {
  const f32 left = static_cast<f32>(u32{title.x}) * target.scale_x;
  const f32 top = static_cast<f32>(u32{title.y}) * target.scale_y;
  const f32 title_width = static_cast<f32>(u32{title.width}) * target.scale_x;
  const f32 title_height = static_cast<f32>(u32{title.height}) * target.scale_y;
  DrawCallState::HostViewport viewport{};
  if (transform) {
    viewport.x = left;
    viewport.y = top;
    viewport.width = title_width;
    viewport.height = title_height;
    viewport.min_depth = title.min_z;
    viewport.max_depth = title.max_z;
  } else {
    viewport.width = static_cast<f32>(target.info.width);
    viewport.height = static_cast<f32>(target.info.height);
    viewport.max_depth = 1.0f;
  }
  const u32 width = target.info.width;
  const u32 height = target.info.height;
  const i32 width_limit = static_cast<i32>(width);
  const i32 height_limit = static_cast<i32>(height);
  const auto round = [](f32 value) { return static_cast<i32>(std::lround(value)); };
  viewport.scissor_left = std::clamp(round(left), 0, width_limit);
  viewport.scissor_top = std::clamp(round(top), 0, height_limit);
  viewport.scissor_right = std::clamp(round(left + title_width), 0, width_limit);
  viewport.scissor_bottom = std::clamp(round(top + title_height), 0, height_limit);
  if (scissor != nullptr) {
    viewport.scissor_left =
        std::max(viewport.scissor_left, ScaleCoordinate(scissor->left, target.scale_x, width));
    viewport.scissor_top =
        std::max(viewport.scissor_top, ScaleCoordinate(scissor->top, target.scale_y, height));
    viewport.scissor_right =
        std::min(viewport.scissor_right, ScaleCoordinate(scissor->right, target.scale_x, width));
    viewport.scissor_bottom =
        std::min(viewport.scissor_bottom, ScaleCoordinate(scissor->bottom, target.scale_y, height));
  }
  return viewport;
}

}  // namespace

StateManager::Impl::Impl(StateManager& owner) : owner(owner) {}

RenderTargets StateManager::Impl::FindTargets() const {
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  TextureManager& manager = render_device.GetTextureManager();
  RenderTargets found;
  if (!device.IsRunning()) {
    return found;
  }
  found.color_addresses = targets;
  found.depth_address = depth;
  found.texture_generation = device.texture_generation.load(std::memory_order_relaxed);
  for (u32 i = 0; i < kernel::xd3d::kRenderTargetCount; ++i) {
    HostTexture* const target = targets[i] != 0 ? manager.GetHostTexture(targets[i]) : nullptr;
    if (target != nullptr) {
      found.colors[i] = target;
      found.color_count = i + 1;
      found.first_color = found.first_color != nullptr ? found.first_color : target;
    }
  }
  found.bound_depth = depth != 0 ? manager.GetHostTexture(depth) : nullptr;
  found.depth = found.bound_depth;
  if (found.depth != nullptr && found.first_color != nullptr &&
      found.depth->info.sample_count != found.first_color->info.sample_count) {
    REXGPU_WARN_FIRST(1,
                      "a depth target with another sample count than the color target is "
                      "left out");
    found.depth = nullptr;
  }
  return found;
}

bool StateManager::Impl::IsCurrent(const RenderTargets& found) const {
  const RenderDevice::Impl& device = owner.GetRenderDevice().GetImpl();
  return found.color_addresses == targets && found.depth_address == depth &&
         found.texture_generation == device.texture_generation.load(std::memory_order_relaxed);
}

void StateManager::Impl::SetDefaultViewport() {
  const u32 address = targets[0] != 0 ? targets[0] : depth;
  if (address == 0) {
    return;
  }
  const HostTexture* target = owner.GetRenderDevice().GetTextureManager().GetHostTexture(address);
  if (target == nullptr) {
    return;
  }
  const u32 width = GetTitleWidth(*target);
  const u32 height = GetTitleHeight(*target);
  kernel::xd3d::Viewport target_viewport{};
  target_viewport.width = width;
  target_viewport.height = height;
  target_viewport.max_z = 1.0f;
  kernel::xd3d::Rect target_area{};
  target_area.right = static_cast<i32>(width);
  target_area.bottom = static_cast<i32>(height);
  SetDrawInput(viewport, target_viewport);
  SetDrawInput(scissor, target_area);
  viewport_dirty = true;
}

HostTexture* StateManager::Impl::FindMainTarget() const {
  HostTexture* const first =
      targets[0] != 0 ? owner.GetRenderDevice().GetTextureManager().GetHostTexture(targets[0])
                      : nullptr;
  return first != nullptr ? first : FindTargets().GetMainTarget();
}

std::optional<kernel::xd3d::Rect> StateManager::Impl::GetClearBounds() const {
  const HostTexture* target = FindMainTarget();
  if (target == nullptr) {
    return std::nullopt;
  }
  const i32 width = static_cast<i32>(GetTitleWidth(*target));
  const i32 height = static_cast<i32>(GetTitleHeight(*target));
  i32 left = static_cast<i32>(u32{viewport.x});
  i32 top = static_cast<i32>(u32{viewport.y});
  i32 right = left + static_cast<i32>(u32{viewport.width});
  i32 bottom = top + static_cast<i32>(u32{viewport.height});
  if (scissor_enable) {
    left = std::max<i32>(left, scissor.left);
    top = std::max<i32>(top, scissor.top);
    right = std::min<i32>(right, scissor.right);
    bottom = std::min<i32>(bottom, scissor.bottom);
  }
  if (left <= 0 && top <= 0 && right >= width && bottom >= height) {
    return std::nullopt;
  }
  kernel::xd3d::Rect bounds{};
  bounds.left = left;
  bounds.top = top;
  bounds.right = right;
  bounds.bottom = bottom;
  return bounds;
}

void StateManager::Impl::UnbindTexture(HostTexture& texture, bool keep_bindings) {
  const HostTexture* content = texture.shared != nullptr ? texture.shared : &texture;
  const bool is_shared = texture.shared != nullptr || !texture.sharing_headers.empty();
  for (u32 i = 0; i < kernel::xd3d::kTextureCount; ++i) {
    if (title_textures[i] == content && (!is_shared || textures[i] == texture.title_address)) {
      title_textures[i] = nullptr;
    }
    if (project_textures[i] == content && !is_shared) {
      project_textures[i] = nullptr;
    }
    if (!keep_bindings && texture.title_address != 0 && textures[i] == texture.title_address) {
      textures[i] = 0;
    }
    UpdateSlotBinding(i);
  }
  if (texture.title_address != 0) {
    for (u32& target : targets) {
      if (target == texture.title_address) {
        target = keep_bindings ? target : 0;
        targets_dirty = true;
      }
    }
    if (depth == texture.title_address) {
      depth = keep_bindings ? depth : 0;
      targets_dirty = true;
    }
    if (!keep_bindings) {
      auto_back_buffer = auto_back_buffer == texture.title_address ? 0 : auto_back_buffer;
      auto_depth = auto_depth == texture.title_address ? 0 : auto_depth;
    }
  }
}

void StateManager::Impl::UnbindBuffer(u32 address) {
  for (u32 i = 0; i < kernel::xd3d::kStreamCount; ++i) {
    if (stream_sources[i].buffer == address) {
      stream_sources[i] = {};
    }
    if (streams[i].buffer == address) {
      streams[i] = {};
      streams_dirty = true;
    }
  }
  if (indices == address) {
    indices = 0;
  }
}

bool StateManager::Impl::HasStreamData(u32 stream) const {
  const Stream& last = streams[stream];
  if (last.buffer == 0 || stream_sources[stream].buffer != 0) {
    return last.buffer != 0;
  }
  RenderDevice& render_device = owner.GetRenderDevice();
  const kernel::xd3d::DeviceConstants* constants = render_device.GetConstants();
  const auto header = render_device.GetMemory().Load<kernel::xd3d::BufferHeader>(last.buffer);
  if (constants == nullptr || !header) {
    return false;
  }
  const auto& fetch = constants->vertex_fetch[kStreamZeroFetchConstant - stream];
  return u32{fetch[0]} == header->address + last.offset &&
         u32{fetch[1]} == header->size - last.offset;
}

void StateManager::Impl::UpdateSlotBinding(u32 slot) {
  const std::optional<u32> format = GetTextureFormat(slot);
  const std::optional<u32> min_level = min_mip_levels[slot];
  const std::optional<u32> max_level = max_mip_levels[slot];
  // A fetch constant has 4 bits for a level, so all limits from 255 up have one effect.
  const auto to_byte = [](std::optional<u32> level) {
    return static_cast<u8>(std::min(level.value_or(0), u32{0xFF}));
  };
  const u32 flags = (project_textures[slot] != nullptr ? TextureSlotBinding::kProjectTexture : 0u) |
                    (format ? TextureSlotBinding::kTitleFormat : 0u) |
                    (min_level ? TextureSlotBinding::kMinMipLevel : 0u) |
                    (max_level ? TextureSlotBinding::kMaxMipLevel : 0u);
  slot_bindings[slot] = {.texture = GetTexture(slot),
                         .format = format.value_or(0),
                         .flags = static_cast<u16>(flags),
                         .min_mip_level = to_byte(min_level),
                         .max_mip_level = to_byte(max_level)};
  ++slot_binding_serial;
}

StateManager::StateManager(RenderDevice& device)
    : kernel::xd3d::StateManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

StateManager::~StateManager() = default;

void StateManager::SetHostTexture(u32 sampler, HostTexture* texture) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || sampler >= kernel::xd3d::kTextureCount) {
    return;
  }
  Impl& impl = GetImpl();
  impl.project_textures[sampler] = texture;
  impl.project_formats[sampler] = texture != nullptr ? texture->title_format : 0;
  impl.UpdateSlotBinding(sampler);
}

HostTexture* StateManager::GetHostTexture(u32 sampler) const {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || sampler >= kernel::xd3d::kTextureCount) {
    return nullptr;
  }
  const Impl& impl = GetImpl();
  HostTexture* texture = impl.GetTexture(sampler);
  if (const std::optional<u32> title_format = impl.GetTextureFormat(sampler);
      texture != nullptr && title_format && !texture->surface) {
    SetViewFields(device.host, *texture, *title_format, device.texture_generation);
  }
  return texture;
}

HostTexture* StateManager::GetHostRenderTarget(u32 index) const {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || index >= kernel::xd3d::kRenderTargetCount) {
    return nullptr;
  }
  const u32 address = GetImpl().targets[index];
  return address != 0 ? render_device.GetTextureManager().GetHostTexture(address) : nullptr;
}

HostTexture* StateManager::GetHostDepthTarget() const {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return nullptr;
  }
  const u32 address = GetImpl().depth;
  return address != 0 ? render_device.GetTextureManager().GetHostTexture(address) : nullptr;
}

u32 StateManager::GetRenderState(kernel::xd3d::RenderStateType state) {
  if (state != kernel::xd3d::RenderStateType::kScissorTestEnable) {
    return kernel::xd3d::StateManagerBase::GetRenderState(state);
  }
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  return device.IsRunning() && GetImpl().scissor_enable ? 1 : 0;
}

void StateManager::SetRenderState(kernel::xd3d::RenderStateType state, u32 value) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning() || state >= kernel::xd3d::RenderStateType::kCount) {
      return;
    }
    Impl& self = GetImpl();
    self.SetDrawInput(self.render_states[static_cast<size_t>(state)], value);
    if (state == kernel::xd3d::RenderStateType::kScissorTestEnable) {
      self.SetDrawInput(self.scissor_enable, value != 0);
      self.viewport_dirty = true;
      return;
    }
    if (state == kernel::xd3d::RenderStateType::kPresentInterval) {
      render_device.GetPresentManager().SetPresentationInterval(value);
    }
  }
  kernel::xd3d::StateManagerBase::SetRenderState(state, value);
}

void StateManager::SetSamplerState(u32 sampler, kernel::xd3d::SamplerStateType state, u32 value) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return;
    }
    if (sampler < kernel::xd3d::kTextureCount) {
      Impl& self = GetImpl();
      if (state == kernel::xd3d::SamplerStateType::kMinMipLevel) {
        self.min_mip_levels[sampler] = value;
        self.UpdateSlotBinding(sampler);
      } else if (state == kernel::xd3d::SamplerStateType::kMaxMipLevel) {
        self.max_mip_levels[sampler] = value;
        self.UpdateSlotBinding(sampler);
      }
    }
  }
  kernel::xd3d::StateManagerBase::SetSamplerState(sampler, state, value);
}

void StateManager::ResetAllState([[maybe_unused]] u32 argument) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return;
  }
  Impl& impl = GetImpl();
  impl.targets_dirty = true;
  impl.viewport_dirty = true;
  impl.streams_dirty = true;
  device.texture_generation.fetch_add(1, std::memory_order_relaxed);
  render_device.GetDrawManager().GetImpl().MarkAllDirty();
}

void StateManager::SetSurfaceInfo([[maybe_unused]] u32 argument) {}

void StateManager::SetViewport(MappedPtr<const kernel::xd3d::Viewport> viewport) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || !viewport) {
    return;
  }
  Impl& impl = GetImpl();
  kernel::xd3d::Viewport clamped = *viewport;
  const u32 address = impl.targets[0] != 0 ? impl.targets[0] : impl.depth;
  const HostTexture* target =
      address != 0 ? render_device.GetTextureManager().GetHostTexture(address) : nullptr;
  if (target != nullptr) {
    clamped.width = ClampExtent(clamped.x, clamped.width, GetTitleWidth(*target));
    clamped.height = ClampExtent(clamped.y, clamped.height, GetTitleHeight(*target));
  }
  impl.SetDrawInput(impl.viewport, clamped);
  impl.viewport_dirty = true;
}

void StateManager::GetViewport(MappedPtr<kernel::xd3d::Viewport> viewport) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning() && viewport) {
    *viewport = GetImpl().viewport;
  }
}

void StateManager::SetScissorRect(MappedPtr<const kernel::xd3d::Rect> rect) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || !rect) {
    return;
  }
  Impl& impl = GetImpl();
  impl.SetDrawInput(impl.scissor, *rect);
  impl.viewport_dirty = true;
}

void StateManager::GetScissorRect(MappedPtr<kernel::xd3d::Rect> rect) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning() && rect) {
    *rect = GetImpl().scissor;
  }
}

void StateManager::SetClipPlane(u32 index, MappedPtr<const be_f32> plane) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || !plane || index >= kernel::xd3d::kClipPlaneCount) {
    return;
  }
  const be_f32* const source = plane.GetHostPtr();
  std::array<f32, 4> values{};
  for (u32 i = 0; i < 4; ++i) {
    values[i] = source[i];
  }
  Impl& impl = GetImpl();
  impl.SetDrawInput(impl.clip_planes[index], values);
}

void StateManager::GetClipPlane(u32 index, MappedPtr<be_f32> plane) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning() && plane && index < kernel::xd3d::kClipPlaneCount) {
    be_f32* const destination = plane.GetHostPtr();
    for (u32 i = 0; i < 4; ++i) {
      destination[i] = GetImpl().clip_planes[index][i];
    }
  }
}

void StateManager::SetRenderTarget(u32 index, u32 surface) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || index >= kernel::xd3d::kRenderTargetCount) {
    return;
  }
  Impl& impl = GetImpl();
  impl.SetTargetAddress(impl.targets[index], surface);
  TextureManager::Impl& textures = GetRenderDevice().GetTextureManager().GetImpl();
  textures.CancelSurfaceDestroy(surface);
  textures.ShareTitleContent(surface);
  if (index == 0) {
    impl.SetDefaultViewport();
  }
}

u32 StateManager::GetRenderTarget(u32 index) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 surface = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning() || index >= kernel::xd3d::kRenderTargetCount) {
      return 0;
    }
    surface = GetImpl().targets[index];
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (surface != 0) {
    render_device.AddResourceReference(surface);
  }
  return surface;
}

void StateManager::SetDepthStencilSurface(u32 surface) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return;
  }
  Impl& impl = GetImpl();
  impl.SetTargetAddress(impl.depth, surface);
  GetRenderDevice().GetTextureManager().GetImpl().CancelSurfaceDestroy(surface);
  if (impl.targets[0] == 0) {
    impl.SetDefaultViewport();
  }
}

u32 StateManager::GetDepthStencilSurface() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 surface = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return 0;
    }
    surface = GetImpl().depth;
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (surface != 0) {
    render_device.AddResourceReference(surface);
  }
  return surface;
}

void StateManager::SetVertexShader(u32 shader) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning()) {
    Impl& impl = GetImpl();
    impl.SetDrawInput(impl.vertex_shader, shader);
    GetRenderDevice().GetShaderManager().GetImpl().ApplyLiterals(shader);
  }
}

void StateManager::GetVertexShader(MappedPtr<be_u32> shader) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 address = 0;
  {
    std::lock_guard lock(device.mutex);
    if (device.IsRunning()) {
      address = GetImpl().vertex_shader;
    }
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (address != 0) {
    render_device.AddResourceReference(address);
  }
  if (shader) {
    *shader = address;
  }
}

void StateManager::SetPixelShader(u32 shader) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning()) {
    Impl& impl = GetImpl();
    impl.SetDrawInput(impl.pixel_shader, shader);
    GetRenderDevice().GetShaderManager().GetImpl().ApplyLiterals(shader);
  }
}

void StateManager::GetPixelShader(MappedPtr<be_u32> shader) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 address = 0;
  {
    std::lock_guard lock(device.mutex);
    if (device.IsRunning()) {
      address = GetImpl().pixel_shader;
    }
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (address != 0) {
    render_device.AddResourceReference(address);
  }
  if (shader) {
    *shader = address;
  }
}

void StateManager::SetVertexDeclaration(u32 declaration) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  if (device.IsRunning()) {
    GetImpl().vertex_declaration = declaration;
    GetImpl().declaration_unread = true;
  }
}

u32 StateManager::GetVertexDeclaration() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 declaration = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return 0;
    }
    declaration = GetImpl().vertex_declaration;
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (declaration != 0) {
    render_device.AddResourceReference(declaration);
  }
  return declaration;
}

void StateManager::SetTexture(u32 sampler, u32 texture, [[maybe_unused]] u64 pending) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || sampler >= kernel::xd3d::kTextureCount) {
    return;
  }
  Impl& impl = GetImpl();
  RepeatedTexture& repeated = impl.repeated_textures[sampler];
  const bool can_repeat = impl.textures[sampler] == texture &&
                          impl.project_textures[sampler] == nullptr && repeated.texture != nullptr;
  impl.textures[sampler] = texture;
  impl.project_textures[sampler] = nullptr;
  if (texture == 0) {
    impl.UpdateSlotBinding(sampler);
    return;
  }
  TextureManager::Impl& manager = *device.texture_manager;
  manager.repeated_texture = can_repeat ? &repeated : nullptr;
  manager.returned_repeated_texture = false;
  HostTexture* const host_texture = manager.owner.GetHostTexture(texture);
  manager.repeated_texture = nullptr;
  if (host_texture != nullptr) {
    host_texture->last_use = device.frames.GetSubmitValue();
  }
  const bool returned_repeated = std::exchange(manager.returned_repeated_texture, false);
  kernel::xd3d::DeviceConstants* constants = render_device.GetConstants();
  if (returned_repeated && constants != nullptr && host_texture == repeated.texture &&
      host_texture == impl.title_textures[sampler] && manager.HasEqualSerials(repeated)) {
    // An override can have changed the header after the call of the base.
    const std::array<u32, 6> header_words = CopyFetchWords(repeated.header->fetch);
    if (header_words == repeated.fetch) {
      WriteTextureFetch(*constants, sampler, header_words);
      return;
    }
  }
  repeated = {};
  impl.title_textures[sampler] = host_texture;
  impl.title_formats[sampler] = std::nullopt;
  if (constants == nullptr) {
    impl.UpdateSlotBinding(sampler);
    return;
  }
  const auto* header =
      device.title_view->TranslateVirtual<const kernel::xd3d::TextureHeader*>(texture);
  const std::array<u32, 6> header_words = CopyFetchWords(header->fetch);
  WriteTextureFetch(*constants, sampler, header_words);
  std::array<u32, 6> words{};
  std::ranges::transform(header_words, words.begin(),
                         [](u32 word) { return rex::byte_swap(word); });
  const u32 sign_modes = (words[0] >> 2) & 0xFF;
  const i32 exponent_bias = static_cast<i32>(words[3] << 13) >> 26;
  const bool has_header =
      host_texture != nullptr && !host_texture->surface && HasTitleAddress(*host_texture, texture);
  if (has_header) {
    impl.title_formats[sampler] =
        GetCurrentViewFormat(*host_texture, std::bit_cast<xenos::TextureFetch>(words));
  }
  impl.UpdateSlotBinding(sampler);
  if (has_header && !impl.title_formats[sampler]) {
    impl.title_formats[sampler] = manager.ReadHeaderFormat(*host_texture, *header);
    impl.UpdateSlotBinding(sampler);
  }
  if (has_header && impl.title_formats[sampler]) {
    repeated = manager.MakeRepeatedTexture(*host_texture, texture, *header, words);
  }
  const u32 value_slots = host_texture != nullptr && device.shader_manager != nullptr
                              ? device.shader_manager->GetTextureValueSlots()
                              : 0;
  if (value_slots != 0) {
    const TextureValueNeed need = GetTextureValueNeed(
        {.fetch = std::bit_cast<xenos::TextureFetch>(words),
         .view_format = impl.title_formats[sampler].value_or(host_texture->title_format),
         .format = host_texture->format,
         .exponent = host_texture->surface ? host_texture->exponent_bias : 0,
         .holds_numbers = host_texture->surface});
    if (need == TextureValueNeed::kUnsupported) {
      REXGPU_WARN_FIRST(
          8,
          "The texture 0x{:08X} of format {} has the sign modes 0x{:02X}, the number format {} and "
          "the exponent bias {}, which the value rows do not give",
          texture, words[1] & kFormatMask, sign_modes, words[3] & 1, exponent_bias);
    } else if (need == TextureValueNeed::kRows && sampler >= value_slots) {
      REXGPU_WARN_FIRST(
          8,
          "The texture 0x{:08X} of format {} has the sign modes 0x{:02X}, the number format {} and "
          "the exponent bias {}, and the [[value_texture]] rules hold no rows for slot {}",
          texture, words[1] & kFormatMask, sign_modes, words[3] & 1, exponent_bias, sampler);
    }
    return;
  }
  if (host_texture != nullptr &&
      (exponent_bias != 0 || !HasTitleValues(host_texture->title_format, host_texture->format))) {
    REXGPU_WARN_FIRST(
        8,
        "The texture 0x{:08X} of format {} has the sign modes 0x{:02X}, the number format {} and "
        "the exponent bias {}, which a fast texture fetch does not apply",
        texture, words[1] & kFormatMask, sign_modes, words[3] & 1, exponent_bias);
  }
}

u32 StateManager::GetTexture(u32 sampler) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 texture = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning() || sampler >= kernel::xd3d::kTextureCount) {
      return 0;
    }
    texture = GetImpl().textures[sampler];
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (texture != 0) {
    render_device.AddResourceReference(texture);
  }
  return texture;
}

void StateManager::SetStreamSource(u32 stream, u32 buffer, u32 offset, u32 stride,
                                   [[maybe_unused]] u64 pending) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning() || stream >= kernel::xd3d::kStreamCount) {
    return;
  }
  Impl& impl = GetImpl();
  impl.streams_dirty = true;
  if (buffer == 0) {
    impl.stream_sources[stream] = {.stride = stride};
    if (stride != 0) {
      impl.streams[stream].stride = stride;
    }
    return;
  }
  const Impl::Stream source{.buffer = buffer, .offset = offset, .stride = stride};
  impl.stream_sources[stream] = source;
  impl.streams[stream] = source;
  kernel::xd3d::DeviceConstants* constants = render_device.GetConstants();
  if (constants == nullptr) {
    return;
  }
  const auto* header =
      device.title_view->TranslateVirtual<const kernel::xd3d::BufferHeader*>(buffer);
  device.buffer_manager->PrefetchBuffer(buffer);
  constants->vertex_fetch[kStreamZeroFetchConstant - stream][0] = header->address + offset;
  constants->vertex_fetch[kStreamZeroFetchConstant - stream][1] = header->size - offset;
}

u32 StateManager::GetStreamSource(u32 stream, MappedPtr<be_u32> offset, MappedPtr<be_u32> stride) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::unique_lock lock(device.mutex);
  if (!device.IsRunning() || stream >= kernel::xd3d::kStreamCount) {
    return 0;
  }
  const Impl::Stream source = GetImpl().stream_sources[stream];
  if (offset) {
    *offset = source.offset;
  }
  if (stride) {
    *stride = source.stride;
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  lock.unlock();
  if (source.buffer != 0) {
    render_device.AddResourceReference(source.buffer);
  }
  return source.buffer;
}

void StateManager::SetIndices(u32 buffer) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsRunning()) {
    return;
  }
  GetImpl().indices = buffer;
  if (buffer != 0) {
    device.buffer_manager->PrefetchBuffer(buffer);
  }
}

u32 StateManager::GetIndices() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  u32 buffer = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return 0;
    }
    buffer = GetImpl().indices;
  }
  // AddResourceReference can call a function of the title, which must not run under the lock.
  if (buffer != 0) {
    render_device.AddResourceReference(buffer);
  }
  return buffer;
}

void StateManager::UnsetAll() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  u32 back_buffer = 0;
  u32 depth = 0;
  {
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return;
    }
    const Impl& impl = GetImpl();
    if (impl.targets[0] == impl.auto_back_buffer) {
      back_buffer = impl.auto_back_buffer;
    }
    if (impl.depth == impl.auto_depth) {
      depth = impl.auto_depth;
    }
  }
  for (u32 sampler = 0; sampler < kernel::xd3d::kTextureCount; ++sampler) {
    SetTexture(sampler, 0, 0);
  }
  for (u32 stream = 0; stream < kernel::xd3d::kStreamCount; ++stream) {
    SetStreamSource(stream, 0, 0, 0, 0);
  }
  {
    std::lock_guard lock(device.mutex);
    for (Impl::Stream& source : GetImpl().stream_sources) {
      source.stride = kUnsetStreamStride;
    }
  }
  SetIndices(0);
  SetVertexShader(0);
  SetPixelShader(0);
  SetVertexDeclaration(0);
  for (u32 index = 1; index < kernel::xd3d::kRenderTargetCount; ++index) {
    SetRenderTarget(index, 0);
  }
  SetRenderTarget(0, back_buffer);
  SetDepthStencilSurface(depth);
}

DrawCallState StateManager::GetDrawState() const {
  std::lock_guard lock(GetRenderDevice().GetImpl().mutex);
  Impl& impl = GetImpl();
  return impl.GetDrawState(impl.FindTargets(), xenos::PrimitiveType::kTriangleList,
                           GetRenderDevice().GetRegisters());
}

DrawCallState StateManager::Impl::GetDrawState(const RenderTargets& found,
                                               xenos::PrimitiveType primitive,
                                               const kernel::xd3d::DeviceRegisters* registers) {
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  if (registers == nullptr || !device.IsRunning()) {
    return DrawCallState{};
  }
  DrawCallState draw;
  HostTexture* target = found.GetMainTarget();
  if (target != nullptr && !target->scale_decided && !target->surface &&
      !target->from_title_header) {
    render_device.GetTextureManager().GetImpl().GetAttachment(*target);
  }
  const auto shadow = [this](kernel::xd3d::RenderStateType type) {
    return render_states[static_cast<size_t>(type)];
  };
  draw.vertex_shader_hash = 0;
  if (const ShaderResource* shader = device.FindShader(vertex_shader)) {
    draw.vertex_shader_hash = shader->hash;
  }
  draw.pixel_shader_hash = 0;
  if (const ShaderResource* shader = device.FindShader(pixel_shader)) {
    draw.pixel_shader_hash = shader->hash;
  }

  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.value = registers->mode_control;
  xenos::reg::RB_DEPTHCONTROL depth_control{};
  depth_control.value = registers->depth_control;
  xenos::reg::RB_COLORCONTROL color_control{};
  color_control.value = registers->color_control;
  const bool polygonal = draw_state::IsPrimitivePolygonal(false, primitive);

  const u32 blend_controls[kernel::xd3d::kRenderTargetCount] = {
      registers->blend_control0, registers->blend_control1, registers->blend_control2,
      registers->blend_control3};
  constexpr kernel::xd3d::RenderStateType kColorWrite[kernel::xd3d::kRenderTargetCount] = {
      kernel::xd3d::RenderStateType::kColorWriteEnable,
      kernel::xd3d::RenderStateType::kColorWriteEnable1,
      kernel::xd3d::RenderStateType::kColorWriteEnable2,
      kernel::xd3d::RenderStateType::kColorWriteEnable3};
  const u32 color_mask = registers->color_mask;
  const auto blend_shadow = shadow(kernel::xd3d::RenderStateType::kAlphaBlendEnable);
  for (u32 i = 0; i < kernel::xd3d::kRenderTargetCount; ++i) {
    xenos::reg::RB_BLENDCONTROL control{};
    control.value = blend_controls[i];
    BlendState& blend = draw.blend[i];
    blend.source = control.color_srcblend;
    blend.destination = control.color_destblend;
    blend.op = control.color_comb_fcn;
    blend.source_alpha = control.alpha_srcblend;
    blend.destination_alpha = control.alpha_destblend;
    blend.op_alpha = control.alpha_comb_fcn;
    const bool opaque = blend.source == xenos::BlendFactor::kOne &&
                        blend.destination == xenos::BlendFactor::kZero &&
                        blend.op == xenos::BlendOp::kAdd &&
                        blend.source_alpha == xenos::BlendFactor::kOne &&
                        blend.destination_alpha == xenos::BlendFactor::kZero &&
                        blend.op_alpha == xenos::BlendOp::kAdd;
    blend.enable = blend_shadow ? *blend_shadow != 0 : !opaque;
    if (blend.enable && blend.op_alpha == xenos::BlendOp::kAdd &&
        xenos::GetAlphaSlotFactor(blend.source_alpha) == xenos::BlendFactor::kSrcAlpha &&
        xenos::GetAlphaSlotFactor(blend.destination_alpha) ==
            xenos::BlendFactor::kOneMinusSrcAlpha) {
      // The title format has two bits of alpha, which round a blend over an opaque pixel back up.
      const HostTexture* color = found.colors[i];
      if (color != nullptr &&
          GetTitleFormat(color->title_format) == xenos::TextureFormat::k_2_10_10_10_FLOAT_EDRAM) {
        blend.source_alpha = xenos::BlendFactor::kOne;
        blend.destination_alpha = xenos::BlendFactor::kOne;
        blend.op_alpha = xenos::BlendOp::kMax;
      }
    }
    blend.write_mask =
        static_cast<u8>(shadow(kColorWrite[i]).value_or(color_mask >> (4 * i)) & 0xF);
  }
  for (u32 i = 0; i < 4; ++i) {
    draw.blend_factor[i] = registers->blend_factor[i];
  }

  const auto z_shadow = shadow(kernel::xd3d::RenderStateType::kZEnable);
  draw.depth_test = z_shadow ? *z_shadow != 0 : depth_control.z_enable != 0;
  draw.depth_write = draw.depth_test && depth_control.z_write_enable != 0;
  draw.depth_function = depth_control.zfunc;
  const auto stencil_shadow = shadow(kernel::xd3d::RenderStateType::kStencilEnable);
  draw.stencil_test = stencil_shadow ? *stencil_shadow != 0 : depth_control.stencil_enable != 0;
  draw.stencil_front = {.function = depth_control.stencilfunc,
                        .fail = depth_control.stencilfail,
                        .depth_fail = depth_control.stencilzfail,
                        .pass = depth_control.stencilzpass};
  draw.stencil_back = draw.stencil_front;
  if (polygonal && depth_control.backface_enable) {
    draw.stencil_back = {.function = depth_control.stencilfunc_bf,
                         .fail = depth_control.stencilfail_bf,
                         .depth_fail = depth_control.stencilzfail_bf,
                         .pass = depth_control.stencilzpass_bf};
  }
  xenos::reg::RB_STENCILREFMASK front_masks{};
  front_masks.value = registers->stencil_ref_mask;
  xenos::reg::RB_STENCILREFMASK back_masks{};
  back_masks.value = registers->stencil_ref_mask_back;
  const draw_state::StencilReferenceMasks masks = draw_state::GetStencilReferenceMasks(
      front_masks, back_masks, mode, polygonal, depth_control, false);
  draw.stencil_read_mask = static_cast<u8>(masks.front.stencilmask);
  draw.stencil_write_mask = static_cast<u8>(masks.front.stencilwritemask);
  draw.stencil_reference = static_cast<u8>(masks.front.stencilref);

  const draw_state::RasterizerState raster = draw_state::GetRasterizerState(mode, polygonal);
  draw.cull_front = raster.cull_front;
  draw.cull_back = raster.cull_back;
  draw.front_clockwise = raster.front_face_clockwise;
  draw.wireframe = raster.front_polygon_type == xenos::PolygonType::kLines ||
                   (raster.cull_front && raster.back_polygon_type == xenos::PolygonType::kLines);
  const draw_state::PolygonOffset offset =
      draw_state::GetPreferredFacePolygonOffset(mode, polygonal,
                                                {.scale = registers->polygon_offset_front_scale,
                                                 .offset = registers->polygon_offset_front_offset},
                                                {.scale = registers->polygon_offset_back_scale,
                                                 .offset = registers->polygon_offset_back_offset});
  draw.depth_bias = offset.offset;
  draw.depth_bias_slope = offset.scale * xenos::kPolygonOffsetScaleSubpixelUnit;
  if (const HostTexture* depth_target = found.bound_depth) {
    draw.depth_bias_slope *= std::max(depth_target->scale_x, depth_target->scale_y);
  }

  draw.alpha_test = color_control.alpha_test_enable != 0;
  draw.alpha_function = color_control.alpha_func;
  draw.alpha_reference = registers->alpha_ref;
  if (color_control.alpha_to_mask_enable) {
    REXGPU_WARN_FIRST(1, "Alpha to mask is not supported, the draws cover all samples");
  }

  draw.alpha_to_coverage = false;

  xenos::reg::PA_CL_CLIP_CNTL clip{};
  clip.value = registers->clip_control;
  draw.clip_plane_mask = clip.clip_disable ? 0 : clip.ucp_ena;
  draw.clip_plane_cull_only = clip.ucp_cull_only_ena != 0;
  draw.depth_clamp = clip.clip_disable != 0;
  draw.clip_planes = clip_planes;

  draw.viewport = {};
  if (target != nullptr) {
    xenos::reg::PA_CL_VTE_CNTL vte{};
    vte.value = registers->vertex_transform_control;
    const bool transform = vte.vport_x_scale_ena != 0;
    const u64 list_number = device.frames.GetListNumber();
    if (viewport_dirty || targets_dirty || apply_transform != transform ||
        viewport_list_number != list_number) {
      host_viewport =
          MakeHostViewport(viewport, scissor_enable ? &scissor : nullptr, transform, *target);
      apply_transform = transform;
      viewport_list_number = list_number;
      viewport_dirty = false;
      targets_dirty = false;
    }
    draw.viewport = host_viewport;
  }
  return draw;
}

Result<void> StateManager::OnAttachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  impl.targets = {};
  impl.depth = 0;
  impl.auto_back_buffer = 0;
  impl.auto_depth = 0;
  impl.SetDrawInput(impl.vertex_shader, 0);
  impl.SetDrawInput(impl.pixel_shader, 0);
  impl.vertex_declaration = 0;
  impl.indices = 0;
  impl.textures = {};
  impl.title_textures = {};
  impl.project_textures = {};
  impl.title_formats = {};
  impl.stream_sources = {};
  impl.streams = {};
  impl.SetDrawInput(impl.viewport, {});
  impl.SetDrawInput(impl.scissor, {});
  impl.SetDrawInput(impl.clip_planes, {});
  impl.SetDrawInput(impl.render_states, {});
  impl.min_mip_levels = {};
  impl.max_mip_levels = {};
  impl.targets_dirty = true;
  impl.viewport_dirty = true;
  impl.streams_dirty = true;
  impl.SetDrawInput(impl.scissor_enable, false);
  for (u32 slot = 0; slot < kernel::xd3d::kTextureCount; ++slot) {
    impl.UpdateSlotBinding(slot);
  }
  return Ok();
}

void StateManager::OnDetachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  if (device.abandoned) {
    return;
  }
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  impl.title_textures = {};
  impl.project_textures = {};
  for (u32 slot = 0; slot < kernel::xd3d::kTextureCount; ++slot) {
    impl.UpdateSlotBinding(slot);
  }
}

}  // namespace rex::gpu::xd3d
