/**
 * @file        tests/unit/gpu/spirv_execution_test.cpp
 * @brief       Results of translated SPIR-V pixel shaders on a Vulkan device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/ucode.h>

#include "gpu/color_conversion_cases.h"
#include "gpu/interpreter_cases.h"
#include "gpu/shader_translate_fixture.h"
#include "gpu/texture_rule_cases.h"
#include "gpu/ucode_corpus.h"
#include "gpu/vulkan_test_device.h"
#include "gpu/xenos/host/vulkan/vulkan_objects.h"

namespace rex::test {
namespace {

namespace spirv_shaders {
#include "gpu/xenos/shaders/vulkan_spirv/fullscreen_cw_vs.h"
}  // namespace spirv_shaders

struct SPIRVDraw {
  std::array<texture_rules::Float4, 8> constants = {};
  rex::xenos::TextureFetch fetch = {};
  rex::u32 texture_conversion_bits = 0;
  rex::u8 texture_swizzled_signs = 0;
  texture_rules::Float4 layer_border_color = {};
};

/** A VulkanTestDevice that draws with the run-time SPIR-V translator's pixel shaders. */
class SPIRVDevice : public VulkanTestDevice {
 public:
  /** @return The translator features that the device supports and enables. */
  rex::gpu::SPIRVShaderTranslator::Features GetTranslatorFeatures() const {
    rex::gpu::SPIRVShaderTranslator::Features features(false);
    features.spirv_version = spv::Spv_1_5;
    features.max_storage_buffer_range = UINT32_MAX;
    features.image_view_format_swizzle = true;
    features.signed_zero_inf_nan_preserve_float32 =
        float_controls_.shaderSignedZeroInfNanPreserveFloat32;
    features.denorm_flush_to_zero_float32 = float_controls_.shaderDenormFlushToZeroFloat32;
    features.rounding_mode_rte_float32 = float_controls_.shaderRoundingModeRTEFloat32;
    return features;
  }

  /**
   * Draws each draw into its own pixel.
   *
   * @param shader A translated pixel shader with the features of GetTranslatorFeatures.
   * @param draws The state of each draw.
   * @param texture The texture and sampler of every fetch. Zeros without one.
   * @return The first color output of every draw.
   */
  std::vector<texture_rules::Float4> Run(
      const PreparedSPIRV& shader, const std::vector<SPIRVDraw>& draws,
      const std::optional<texture_rules::TextureRuleTexture>& texture) {
    using rex::u32;
    REQUIRE(!draws.empty());
    const auto width = static_cast<u32>(draws.size());

    Bound bound;
    Sets sets = CreateSets(shader.GetShader(), bound);
    CreatePipeline(shader.Words(), width, bound);
    CheckValidation();
    WriteConstants(shader.GetShader(), draws, texture && texture->point_sampled, sets, bound);
    BeginCommands(bound);
    if (sets.textures != VK_NULL_HANDLE) {
      WriteTextures(shader.GetShader(), texture.value_or(texture_rules::TextureRuleTexture{}), sets,
                    bound);
    }

    const VkImage target =
        CreateImage(VK_IMAGE_TYPE_2D, kTargetFormat, {width, 1, 1}, 1, 1,
                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, bound);
    const VkImageView target_view =
        CreateView(target, VK_IMAGE_VIEW_TYPE_2D, kTargetFormat, 1, 1, bound);
    const size_t size = sizeof(texture_rules::Float4) * width;
    const Buffer readback = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, bound);

    Transition(bound.list, target, VK_IMAGE_LAYOUT_UNDEFINED,
               VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo attachment = {};
    attachment.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    attachment.imageView = target_view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    std::ranges::fill(attachment.clearValue.color.float32, -12345.0f);
    VkRenderingInfo rendering = {};
    rendering.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    rendering.renderArea.extent = {width, 1};
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vk_.vkCmdBeginRendering(bound.list, &rendering);
    vk_.vkCmdBindPipeline(bound.list, VK_PIPELINE_BIND_POINT_GRAPHICS, bound.pipeline);
    BindSet(bound, rex::gpu::SPIRVShaderTranslator::kDescriptorSetSharedMemoryAndEDRAM,
            sets.shared_memory);
    if (sets.textures != VK_NULL_HANDLE) {
      BindSet(bound, rex::gpu::SPIRVShaderTranslator::kDescriptorSetTexturesPixel, sets.textures);
    }
    for (u32 i = 0; i < width; ++i) {
      std::array<u32, rex::gpu::SPIRVShaderTranslator::kConstantBufferCount> offsets;
      offsets.fill(sets.constant_stride * i);
      vk_.vkCmdBindDescriptorSets(
          bound.list, VK_PIPELINE_BIND_POINT_GRAPHICS, bound.pipeline_layout,
          rex::gpu::SPIRVShaderTranslator::kDescriptorSetConstants, 1, &sets.constants,
          static_cast<u32>(offsets.size()), offsets.data());
      const VkRect2D scissor = {{static_cast<rex::i32>(i), 0}, {1, 1}};
      vk_.vkCmdSetScissor(bound.list, 0, 1, &scissor);
      vk_.vkCmdDraw(bound.list, 3, 1, 0, 0);
    }
    vk_.vkCmdEndRendering(bound.list);
    Transition(bound.list, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy copy = {};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {width, 1, 1};
    vk_.vkCmdCopyImageToBuffer(bound.list, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &copy);
    Execute(bound);

    std::vector<texture_rules::Float4> pixels(width);
    std::memcpy(pixels.data(), readback.mapped, size);
    return pixels;
  }

  /**
   * Runs a compute shader that converts each input on its own.
   *
   * @param emit Returns the uint result for the uint input, with the GLSL.std.450 import.
   */
  template <typename Emit>
  std::vector<rex::u32> Convert(std::span<const rex::u32> inputs, const Emit& emit) {
    Bound bound;
    const std::vector<rex::u32> code = BuildConversionShader(emit);
    const size_t size = inputs.size_bytes();
    const Buffer buffer = CreateBuffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, bound);
    std::memcpy(buffer.mapped, inputs.data(), size);

    const VkDescriptorSetLayout set_layout = CreateSetLayout(
        {{0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}}, bound);
    VkPipelineLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &set_layout;
    Check(vk_.vkCreatePipelineLayout(device_, &layout_info, nullptr, &bound.pipeline_layout),
          "vkCreatePipelineLayout");
    bound.cleanup.Add([this, layout = bound.pipeline_layout] {
      vk_.vkDestroyPipelineLayout(device_, layout, nullptr);
    });
    const VkPipelineShaderStageCreateInfo stage = {
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        nullptr,
        0,
        VK_SHADER_STAGE_COMPUTE_BIT,
        CreateShader(code, bound),
        "main",
        nullptr};
    const VkComputePipelineCreateInfo info = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                              nullptr,
                                              0,
                                              stage,
                                              bound.pipeline_layout,
                                              VK_NULL_HANDLE,
                                              0};
    Check(vk_.vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &bound.pipeline),
          "vkCreateComputePipelines");
    bound.cleanup.Add(
        [this, pipeline = bound.pipeline] { vk_.vkDestroyPipeline(device_, pipeline, nullptr); });

    const VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.maxSets = 1;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &pool_size;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Check(vk_.vkCreateDescriptorPool(device_, &pool_info, nullptr, &pool),
          "vkCreateDescriptorPool");
    bound.cleanup.Add([this, pool] { vk_.vkDestroyDescriptorPool(device_, pool, nullptr); });
    VkDescriptorSetAllocateInfo set_info = {};
    set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    set_info.descriptorPool = pool;
    set_info.descriptorSetCount = 1;
    set_info.pSetLayouts = &set_layout;
    VkDescriptorSet set = VK_NULL_HANDLE;
    Check(vk_.vkAllocateDescriptorSets(device_, &set_info, &set), "vkAllocateDescriptorSets");
    WriteBufferDescriptor(set, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, buffer, 0, size);

    BeginCommands(bound);
    vk_.vkCmdBindPipeline(bound.list, VK_PIPELINE_BIND_POINT_COMPUTE, bound.pipeline);
    vk_.vkCmdBindDescriptorSets(bound.list, VK_PIPELINE_BIND_POINT_COMPUTE, bound.pipeline_layout,
                                0, 1, &set, 0, nullptr);
    vk_.vkCmdDispatch(bound.list, static_cast<rex::u32>(inputs.size()), 1, 1);
    Execute(bound);

    std::vector<rex::u32> results(inputs.size());
    std::memcpy(results.data(), buffer.mapped, size);
    return results;
  }

 private:
  template <typename Emit>
  static std::vector<rex::u32> BuildConversionShader(const Emit& emit) {
    rex::gpu::SPIRVBuilder builder(
        spv::Spv_1_0, (rex::gpu::SPIRVShaderTranslator::kSPIRVMagicToolID << 16) | 1, nullptr);
    const spv::Id ext_inst = builder.import("GLSL.std.450");
    builder.addCapability(spv::Capability::Shader);
    builder.setMemoryModel(spv::AddressingModel::Logical, spv::MemoryModel::GLSL450);
    const spv::Id type_int = builder.makeIntType(32);
    const spv::Id type_uint = builder.makeUintType(32);
    const spv::Id type_uint3 = builder.makeVectorType(type_uint, 3);
    std::vector<spv::Id> ids = {builder.makeRuntimeArray(type_uint)};
    builder.addDecoration(ids.back(), spv::Decoration::ArrayStride,
                          static_cast<int>(sizeof(rex::u32)));
    const spv::Id type_buffer = builder.makeStructType(ids, {}, "Values");
    builder.addMemberDecoration(type_buffer, 0, spv::Decoration::Offset, 0);
    builder.addDecoration(type_buffer, spv::Decoration::BufferBlock);
    const spv::Id buffer =
        builder.createVariable(spv::NoPrecision, spv::StorageClass::Uniform, type_buffer, "values");
    builder.addDecoration(buffer, spv::Decoration::DescriptorSet, 0);
    builder.addDecoration(buffer, spv::Decoration::Binding, 0);
    const spv::Id invocation = builder.createVariable(spv::NoPrecision, spv::StorageClass::Input,
                                                      type_uint3, "gl_GlobalInvocationID");
    builder.addDecoration(invocation, spv::Decoration::BuiltIn,
                          static_cast<int>(spv::BuiltIn::GlobalInvocationId));
    spv::Block* entry;
    spv::Function* main = builder.makeFunctionEntry(spv::NoPrecision, builder.makeVoidType(),
                                                    "main", spv::LinkageType::Max, {}, {}, &entry);
    ids = {
        builder.makeIntConstant(0),
        builder.createUnaryOp(spv::Op::OpBitcast, type_int,
                              builder.createCompositeExtract(
                                  builder.createLoad(invocation, spv::NoPrecision), type_uint, 0))};
    const spv::Id element = builder.CreateAccessChain(spv::StorageClass::Uniform, buffer, ids);
    builder.createStore(emit(builder, builder.createLoad(element, spv::NoPrecision), ext_inst),
                        element);
    builder.leaveFunction();
    builder.addExecutionMode(main, spv::ExecutionMode::LocalSize, 1, 1, 1);
    builder.addEntryPoint(spv::ExecutionModel::GLCompute, main, "main")->addIdOperand(invocation);
    std::vector<unsigned int> words;
    builder.dump(words);
    return std::vector<rex::u32>(words.begin(), words.end());
  }

  struct Sets {
    VkDescriptorSet shared_memory = VK_NULL_HANDLE;
    VkDescriptorSet constants = VK_NULL_HANDLE;
    VkDescriptorSet textures = VK_NULL_HANDLE;
    rex::u32 constant_stride = 0;
  };

  void BindSet(const Bound& bound, rex::u32 index, VkDescriptorSet set) const {
    vk_.vkCmdBindDescriptorSets(bound.list, VK_PIPELINE_BIND_POINT_GRAPHICS, bound.pipeline_layout,
                                index, 1, &set, 0, nullptr);
  }

  VkDescriptorSetLayout CreateSetLayout(const std::vector<VkDescriptorSetLayoutBinding>& bindings,
                                        Bound& bound) {
    VkDescriptorSetLayoutCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    info.bindingCount = static_cast<rex::u32>(bindings.size());
    info.pBindings = bindings.data();
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    Check(vk_.vkCreateDescriptorSetLayout(device_, &info, nullptr, &layout),
          "vkCreateDescriptorSetLayout");
    bound.cleanup.Add(
        [this, layout] { vk_.vkDestroyDescriptorSetLayout(device_, layout, nullptr); });
    return layout;
  }

  Sets CreateSets(const rex::gpu::SPIRVShader& shader, Bound& bound) {
    using rex::u32;
    using Translator = rex::gpu::SPIRVShaderTranslator;
    std::array<std::vector<VkDescriptorSetLayoutBinding>, Translator::kDescriptorSetCount> bindings;
    bindings[Translator::kDescriptorSetSharedMemoryAndEDRAM].push_back(
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    for (u32 i = 0; i < Translator::kConstantBufferCount; ++i) {
      bindings[Translator::kDescriptorSetConstants].push_back(
          {i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    }
    const u32 texture_count = static_cast<u32>(shader.GetTextureBindingsAfterTranslation().size());
    const u32 sampler_count = static_cast<u32>(shader.GetSamplerBindingsAfterTranslation().size());
    for (u32 i = 0; i < texture_count + sampler_count; ++i) {
      bindings[Translator::kDescriptorSetTexturesPixel].push_back(
          {i, i < texture_count ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER, 1,
           VK_SHADER_STAGE_FRAGMENT_BIT, nullptr});
    }
    std::array<VkDescriptorSetLayout, Translator::kDescriptorSetCount> layouts = {};
    for (u32 i = 0; i < Translator::kDescriptorSetCount; ++i) {
      layouts[i] = CreateSetLayout(bindings[i], bound);
    }
    VkPipelineLayoutCreateInfo layout_info = {};
    layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layout_info.setLayoutCount = static_cast<u32>(layouts.size());
    layout_info.pSetLayouts = layouts.data();
    Check(vk_.vkCreatePipelineLayout(device_, &layout_info, nullptr, &bound.pipeline_layout),
          "vkCreatePipelineLayout");
    bound.cleanup.Add([this, layout = bound.pipeline_layout] {
      vk_.vkDestroyPipelineLayout(device_, layout, nullptr);
    });

    const std::array<VkDescriptorPoolSize, 4> sizes = {
        {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1},
         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, Translator::kConstantBufferCount},
         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, std::max(texture_count, u32{1})},
         {VK_DESCRIPTOR_TYPE_SAMPLER, std::max(sampler_count, u32{1})}}};
    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.maxSets = Translator::kDescriptorSetCount;
    pool_info.poolSizeCount = static_cast<u32>(sizes.size());
    pool_info.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    Check(vk_.vkCreateDescriptorPool(device_, &pool_info, nullptr, &pool),
          "vkCreateDescriptorPool");
    bound.cleanup.Add([this, pool] { vk_.vkDestroyDescriptorPool(device_, pool, nullptr); });
    const auto allocate = [&](u32 index) {
      VkDescriptorSetAllocateInfo info = {};
      info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
      info.descriptorPool = pool;
      info.descriptorSetCount = 1;
      info.pSetLayouts = &layouts[index];
      VkDescriptorSet set = VK_NULL_HANDLE;
      Check(vk_.vkAllocateDescriptorSets(device_, &info, &set), "vkAllocateDescriptorSets");
      return set;
    };
    Sets sets;
    sets.shared_memory = allocate(Translator::kDescriptorSetSharedMemoryAndEDRAM);
    sets.constants = allocate(Translator::kDescriptorSetConstants);
    if (texture_count + sampler_count) {
      sets.textures = allocate(Translator::kDescriptorSetTexturesPixel);
    }
    return sets;
  }

  void CreatePipeline(const std::vector<rex::u32>& pixel_shader, rex::u32 width, Bound& bound) {
    const auto make_stage = [](VkShaderStageFlagBits stage, VkShaderModule module) {
      return VkPipelineShaderStageCreateInfo{
          .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .pNext = nullptr,
          .flags = 0,
          .stage = stage,
          .module = module,
          .pName = "main",
          .pSpecializationInfo = nullptr,
      };
    };
    const std::array<VkPipelineShaderStageCreateInfo, 2> stages = {
        make_stage(VK_SHADER_STAGE_VERTEX_BIT, CreateShader(spirv_shaders::kFullscreenCWVS, bound)),
        make_stage(VK_SHADER_STAGE_FRAGMENT_BIT, CreateShader(pixel_shader, bound)),
    };
    VkPipelineVertexInputStateCreateInfo vertex_input = {};
    vertex_input.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    VkPipelineInputAssemblyStateCreateInfo assembly = {};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport viewport = {0.0f, 0.0f, static_cast<rex::f32>(width), 1.0f, 0.0f, 1.0f};
    VkPipelineViewportStateCreateInfo viewports = {};
    viewports.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewports.viewportCount = 1;
    viewports.pViewports = &viewport;
    viewports.scissorCount = 1;
    constexpr VkDynamicState kDynamic = VK_DYNAMIC_STATE_SCISSOR;
    VkPipelineDynamicStateCreateInfo dynamic = {};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = 1;
    dynamic.pDynamicStates = &kDynamic;
    VkPipelineRasterizationStateCreateInfo rasterization = {};
    rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.lineWidth = 1.0f;
    const VkPipelineMultisampleStateCreateInfo multisample =
        rex::gpu::vulkan::objects::BuildMultisampleState(VK_SAMPLE_COUNT_1_BIT);
    VkPipelineColorBlendAttachmentState attachment = {};
    attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend = {};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1;
    blend.pAttachments = &attachment;
    VkPipelineRenderingCreateInfo rendering = {};
    rendering.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachmentFormats = &kTargetFormat;
    VkGraphicsPipelineCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    info.pNext = &rendering;
    info.stageCount = static_cast<rex::u32>(stages.size());
    info.pStages = stages.data();
    info.pVertexInputState = &vertex_input;
    info.pInputAssemblyState = &assembly;
    info.pViewportState = &viewports;
    info.pRasterizationState = &rasterization;
    info.pMultisampleState = &multisample;
    info.pColorBlendState = &blend;
    info.pDynamicState = &dynamic;
    info.layout = bound.pipeline_layout;
    Check(
        vk_.vkCreateGraphicsPipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr, &bound.pipeline),
        "vkCreateGraphicsPipelines");
    bound.cleanup.Add(
        [this, pipeline = bound.pipeline] { vk_.vkDestroyPipeline(device_, pipeline, nullptr); });
  }

  void WriteBufferDescriptor(VkDescriptorSet set, rex::u32 binding, VkDescriptorType type,
                             const Buffer& buffer, VkDeviceSize offset, VkDeviceSize range) const {
    const VkDescriptorBufferInfo descriptor = {buffer.buffer, offset, range};
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pBufferInfo = &descriptor;
    vk_.vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }

  void WriteImageDescriptor(VkDescriptorSet set, rex::u32 binding, VkDescriptorType type,
                            const VkDescriptorImageInfo& descriptor) const {
    VkWriteDescriptorSet write = {};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = type;
    write.pImageInfo = &descriptor;
    vk_.vkUpdateDescriptorSets(device_, 1, &write, 0, nullptr);
  }

  void WriteConstants(const rex::gpu::SPIRVShader& shader, const std::vector<SPIRVDraw>& draws,
                      bool point_sampled, Sets& sets, Bound& bound) {
    using rex::u32;
    using Translator = rex::gpu::SPIRVShaderTranslator;
    using SystemConstants = Translator::SystemConstants;
    const auto& registers = shader.GetConstantRegisterMap();
    constexpr u32 kAlignment = 256;
    const auto float_size =
        static_cast<u32>(sizeof(texture_rules::Float4) * std::max(registers.float_count, u32{1}));
    const std::array<u32, Translator::kConstantBufferCount> sizes = {
        sizeof(SystemConstants), float_size, float_size, (8 + 32) * sizeof(u32),
        size_t{32} * 6 * sizeof(u32)};
    std::array<u32, Translator::kConstantBufferCount> offsets = {};
    u32 stride = 0;
    for (u32 i = 0; i < Translator::kConstantBufferCount; ++i) {
      offsets[i] = stride;
      stride += (sizes[i] + kAlignment - 1) / kAlignment * kAlignment;
    }
    sets.constant_stride = stride;
    const Buffer constants = CreateBuffer(VkDeviceSize{stride} * draws.size(),
                                          VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, bound);
    for (size_t i = 0; i < draws.size(); ++i) {
      const SPIRVDraw& draw = draws[i];
      rex::u8* const block = constants.mapped + size_t{stride} * i;
      SystemConstants system = {};
      system.flags = Translator::kSysFlagAlphaPassIfLess | Translator::kSysFlagAlphaPassIfEqual |
                     Translator::kSysFlagAlphaPassIfGreater;
      for (rex::f32& scale : system.ndc_scale) {
        scale = 1.0f;
      }
      for (rex::f32& bias : system.color_exp_bias) {
        bias = 1.0f;
      }
      for (u32& signs : system.texture_swizzled_signs) {
        signs = u32{draw.texture_swizzled_signs} * 0x01010101u;
      }
      for (u32 j = 0; j < 32; ++j) {
        system.texture_conversion_bits[j] =
            draw.texture_conversion_bits |
            (point_sampled ? rex::gpu::kTextureConversionPointSampledBit : 0);
        std::memcpy(system.texture_layer_border_colors[j], draw.layer_border_color.data(),
                    sizeof(draw.layer_border_color));
      }
      std::memcpy(block + offsets[Translator::kConstantBufferSystem], &system, sizeof(system));
      for (u32 j = 0; j < draw.constants.size(); ++j) {
        const u32 packed = registers.GetPackedFloatConstantIndex(j);
        if (packed == UINT32_MAX) {
          continue;
        }
        std::memcpy(block + offsets[Translator::kConstantBufferFloatPixel] +
                        sizeof(texture_rules::Float4) * packed,
                    draw.constants[j].data(), sizeof(texture_rules::Float4));
      }
      std::memcpy(block + offsets[Translator::kConstantBufferFetch], &draw.fetch,
                  sizeof(draw.fetch));
    }
    for (u32 i = 0; i < Translator::kConstantBufferCount; ++i) {
      WriteBufferDescriptor(sets.constants, i, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, constants,
                            offsets[i], sizes[i]);
    }
    constexpr VkDeviceSize kSharedMemorySize = 256;
    const Buffer shared_memory =
        CreateBuffer(kSharedMemorySize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, bound);
    WriteBufferDescriptor(sets.shared_memory, 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, shared_memory,
                          0, kSharedMemorySize);
  }

  VkImage CreateTexels(const texture_rules::TextureRuleTexture& texture, VkImageType type,
                       Bound& bound) {
    using rex::u32;
    const bool is_3d = type == VK_IMAGE_TYPE_3D;
    const u32 layer_count = is_3d ? 1 : texture.layer_count;
    // A 3D texture without a depth is one texel of zeros.
    const bool has_volume = is_3d && texture.depth.has_value();
    const u32 mip_count = !is_3d || has_volume ? texture.mip_count : 1;
    const VkExtent3D extent =
        !is_3d || has_volume ? VkExtent3D{texture.width, texture.height, is_3d ? *texture.depth : 1}
                             : VkExtent3D{1, 1, 1};
    const VkImage image =
        CreateImage(type, VK_FORMAT_R32G32B32A32_SFLOAT, extent, mip_count, layer_count,
                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, bound);
    std::vector<VkBufferImageCopy> copies;
    std::vector<texture_rules::Float4> texels;
    for (u32 layer = 0; layer < layer_count; ++layer) {
      for (u32 mip = 0; mip < mip_count; ++mip) {
        VkBufferImageCopy& copy = copies.emplace_back();
        copy.bufferOffset = sizeof(texture_rules::Float4) * texels.size();
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
        copy.imageExtent = {std::max(extent.width >> mip, u32{1}),
                            std::max(extent.height >> mip, u32{1}),
                            std::max(extent.depth >> mip, u32{1})};
        for (u32 z = 0; z < copy.imageExtent.depth; ++z) {
          for (u32 y = 0; y < copy.imageExtent.height; ++y) {
            for (u32 x = 0; x < copy.imageExtent.width; ++x) {
              texels.push_back((!is_3d || has_volume) && texture.texel
                                   ? texture.texel(mip, x, y, is_3d ? z : layer)
                                   : texture_rules::Float4{});
            }
          }
        }
      }
    }
    const size_t size = sizeof(texture_rules::Float4) * texels.size();
    const Buffer upload = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, bound);
    std::memcpy(upload.mapped, texels.data(), size);
    Transition(bound.list, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    vk_.vkCmdCopyBufferToImage(bound.list, upload.buffer, image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               static_cast<u32>(copies.size()), copies.data());
    Transition(bound.list, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    return image;
  }

  VkSampler CreateSampler(const texture_rules::TextureRuleTexture& texture, Bound& bound) {
    using rex::u32;
    static constexpr VkSamplerAddressMode kAddressModes[] = {
        VK_SAMPLER_ADDRESS_MODE_REPEAT,          VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,   VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    VkSamplerCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    info.magFilter = texture.linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.minFilter =
        texture.linear_min.value_or(texture.linear) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    info.mipmapMode =
        texture.linear_mips ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
    info.addressModeU = kAddressModes[static_cast<u32>(texture.clamp_x)];
    info.addressModeV = kAddressModes[static_cast<u32>(texture.clamp_y)];
    info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (info.addressModeU == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE ||
        info.addressModeV == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE) {
      REQUIRE(has_mirror_clamp_);
    }
    info.minLod = texture.min_lod;
    info.maxLod = texture.max_lod.value_or(VK_LOD_CLAMP_NONE);
    VkSamplerCustomBorderColorCreateInfoEXT custom = {};
    VkSamplerBorderColorComponentMappingCreateInfoEXT mapping = {};
    if (info.addressModeU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER ||
        info.addressModeV == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER) {
      REQUIRE(has_custom_border_);
      info.borderColor = VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
      custom.sType = VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT;
      std::memcpy(custom.customBorderColor.float32, texture.border_color.data(),
                  sizeof(texture.border_color));
      custom.format = has_formatless_border_ ? VK_FORMAT_UNDEFINED : VK_FORMAT_R32G32B32A32_SFLOAT;
      info.pNext = &custom;
      if (texture.swaps_components) {
        REQUIRE(has_border_swizzle_);
        mapping.sType = VK_STRUCTURE_TYPE_SAMPLER_BORDER_COLOR_COMPONENT_MAPPING_CREATE_INFO_EXT;
        mapping.components = {VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_R,
                              VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_B};
        custom.pNext = &mapping;
      }
    }
    VkSampler sampler = VK_NULL_HANDLE;
    Check(vk_.vkCreateSampler(device_, &info, nullptr, &sampler), "vkCreateSampler");
    bound.cleanup.Add([this, sampler] { vk_.vkDestroySampler(device_, sampler, nullptr); });
    return sampler;
  }

  void WriteTextures(const rex::gpu::SPIRVShader& shader,
                     const texture_rules::TextureRuleTexture& texture, const Sets& sets,
                     Bound& bound) {
    using rex::u32;
    constexpr u32 kSwapped = 1 | 0 << 3 | 3 << 6 | 2 << 9;
    const VkImageView array_view =
        CreateView(CreateTexels(texture, VK_IMAGE_TYPE_2D, bound), VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                   VK_FORMAT_R32G32B32A32_SFLOAT, texture.mip_count, texture.layer_count, bound,
                   texture.swaps_components ? kSwapped : u32{rex::xenos::REXGPU_SWIZZLE_RGBA});
    VkImageView volume_view = VK_NULL_HANDLE;
    u32 binding = 0;
    for (const auto& texture_binding : shader.GetTextureBindingsAfterTranslation()) {
      VkDescriptorImageInfo descriptor = {};
      descriptor.imageView = array_view;
      if (texture_binding.dimension == rex::xenos::FetchOpDimension::k3DOrStacked) {
        if (volume_view == VK_NULL_HANDLE) {
          volume_view = CreateView(CreateTexels(texture, VK_IMAGE_TYPE_3D, bound),
                                   VK_IMAGE_VIEW_TYPE_3D, VK_FORMAT_R32G32B32A32_SFLOAT,
                                   texture.depth ? texture.mip_count : 1, 1, bound);
        }
        descriptor.imageView = volume_view;
      }
      descriptor.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      WriteImageDescriptor(sets.textures, binding++, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, descriptor);
    }
    VkDescriptorImageInfo descriptor = {};
    descriptor.sampler = CreateSampler(texture, bound);
    for (size_t i = 0; i < shader.GetSamplerBindingsAfterTranslation().size(); ++i) {
      WriteImageDescriptor(sets.textures, binding++, VK_DESCRIPTOR_TYPE_SAMPLER, descriptor);
    }
  }
};

REX_TEST_CASE("SPIR-V converts float32 between 7e3 ties to the nearest code", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = Float32To7e3Cases();
  CheckConversion(
      cases, device.Convert(cases.inputs, [](auto& builder, spv::Id value, spv::Id ext_inst) {
        return rex::gpu::SPIRVShaderTranslator::UnclampedFloat32To7e3(builder, value, ext_inst);
      }));
}

REX_TEST_CASE("SPIR-V rounds float32 7e3 ties up like the console", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = Float32To7e3TieCases();
  CheckConversion(
      cases, device.Convert(cases.inputs, [](auto& builder, spv::Id value, spv::Id ext_inst) {
        return rex::gpu::SPIRVShaderTranslator::UnclampedFloat32To7e3(builder, value, ext_inst);
      }));
}

REX_TEST_CASE("SPIR-V converts a positive NaN to the largest 7e3 code like the console", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = Float32To7e3NaNCases();
  CheckConversion(
      cases, device.Convert(cases.inputs, [](auto& builder, spv::Id value, spv::Id ext_inst) {
        return rex::gpu::SPIRVShaderTranslator::UnclampedFloat32To7e3(builder, value, ext_inst);
      }));
}

REX_TEST_CASE("SPIR-V converts 7e3 to float32 like the CPU", "[gpu]") {
  SPIRVDevice device;
  for (const rex::u32 shift : {0u, 10u, 20u}) {
    INFO("shift " << shift);
    const ConversionCases cases = Float7e3To32Cases(shift);
    CheckConversion(cases, device.Convert(cases.inputs, [shift](auto& builder, spv::Id value,
                                                                spv::Id ext_inst) {
      return rex::gpu::SPIRVShaderTranslator::Float7e3To32(builder, value, shift, true, ext_inst);
    }));
  }
}

REX_TEST_CASE("SPIR-V converts depth to 20e4 like the CPU", "[gpu]") {
  SPIRVDevice device;
  for (const bool round_half_up : {false, true}) {
    for (const bool remap : {false, true}) {
      INFO("round " << round_half_up << " remap " << remap);
      const ConversionCases cases = Float32To20e4Cases(round_half_up, remap);
      CheckConversion(
          cases, device.Convert(cases.inputs, [=](auto& builder, spv::Id value, spv::Id ext_inst) {
            return rex::gpu::SPIRVShaderTranslator::PreClampedDepthTo20e4(
                builder, value, round_half_up, remap, ext_inst);
          }));
    }
  }
}

REX_TEST_CASE("SPIR-V converts -0 depth with the remap to 20e4 0 like the console", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = NegativeZeroRemapTo20e4Cases();
  for (const bool round_half_up : {false, true}) {
    INFO("round " << round_half_up);
    CheckConversion(
        cases, device.Convert(cases.inputs, [=](auto& builder, spv::Id value, spv::Id ext_inst) {
          return rex::gpu::SPIRVShaderTranslator::PreClampedDepthTo20e4(
              builder, value, round_half_up, true, ext_inst);
        }));
  }
}

REX_TEST_CASE("SPIR-V converts 20e4 to depth like the CPU", "[gpu]") {
  SPIRVDevice device;
  for (const rex::u32 shift : {0u, 8u}) {
    for (const bool remap : {false, true}) {
      INFO("shift " << shift << " remap " << remap);
      const ConversionCases cases = Float20e4To32Cases(shift, remap);
      CheckConversion(
          cases, device.Convert(cases.inputs, [=](auto& builder, spv::Id value, spv::Id ext_inst) {
            return rex::gpu::SPIRVShaderTranslator::Depth20e4To32(builder, value, shift, remap,
                                                                  true, ext_inst);
          }));
    }
  }
}

REX_TEST_CASE("SPIR-V keeps the 20e4 codes above 1 through the float32 with the remap", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = Float20e4AboveOneCases();
  for (const bool round_half_up : {false, true}) {
    INFO("round " << round_half_up);
    CheckConversion(
        cases, device.Convert(cases.inputs, [=](auto& builder, spv::Id value, spv::Id ext_inst) {
          const spv::Id depth = rex::gpu::SPIRVShaderTranslator::Depth20e4To32(
              builder, value, 0, true, true, ext_inst);
          return rex::gpu::SPIRVShaderTranslator::PreClampedDepthTo20e4(
              builder, depth, round_half_up, true, ext_inst);
        }));
  }
}

REX_TEST_CASE("SPIR-V encodes linear values as PWL gamma like the CPU", "[gpu]") {
  SPIRVDevice device;
  const ConversionCases cases = LinearToPWLGammaCases();
  CheckConversion(cases,
                  device.Convert(cases.inputs, [](auto& builder, spv::Id value, spv::Id ext_inst) {
                    const spv::Id linear =
                        builder.createUnaryOp(spv::Op::OpBitcast, builder.makeFloatType(32), value);
                    return builder.createUnaryOp(spv::Op::OpBitcast, builder.makeUintType(32),
                                                 rex::gpu::SPIRVShaderTranslator::LinearToPWLGamma(
                                                     builder, linear, false, ext_inst, true));
                  }));
}

}  // namespace
}  // namespace rex::test

namespace {

using rex::test::SPIRVDevice;
using rex::test::SPIRVDraw;
namespace rules = rex::test::texture_rules;
using Group = rules::TextureRuleGroup<SPIRVDraw>;

void CheckGroups(SPIRVDevice& device, std::span<const Group> groups, size_t part = 0,
                 size_t part_count = 1) {
  INFO(device.GetDescription());
  REQUIRE(part < groups.size());
  for (size_t i = part; i < groups.size(); i += part_count) {
    const Group& group = groups[i];
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kPixel;
    options.features = device.GetTranslatorFeatures();
    rex::test::PreparedSPIRV shader(group.ucode, options);
    REQUIRE(shader.Translate());
    REQUIRE(shader.GetTranslation().IsValid());
    rules::CheckTextureRuleResults(group, device.Run(shader, group.draws, group.texture));
  }
}

}  // namespace

REX_TEST_CASE("SPIR-V cube returns every component of its write mask like the interpreter",
              "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  using rex::u32;
  using rules::Float4;
  constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
  constexpr Float4 kKept = {11.0f, 12.0f, 13.0f, 14.0f};
  SPIRVDevice device;
  INFO(device.GetDescription());
  std::vector<SPIRVDraw> draws = rex::test::MakeCubeDraws<SPIRVDraw>();
  for (SPIRVDraw& draw : draws) {
    draw.constants[1] = kKept;
  }
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kPixel;
  options.features = device.GetTranslatorFeatures();
  for (u32 mask = 0b0001; mask <= 0b1111; ++mask) {
    CAPTURE(mask);
    const std::vector<u32> words =
        corpus::AssembleExecs({rules::LoadConstant(0, 0), rules::LoadConstant(1, 1),
                               rex::test::CubeInstruction(1, mask), corpus::Export(kColor0, 1)});
    rex::test::PreparedSPIRV shader(words, options);
    REQUIRE(shader.Translate());
    REQUIRE(shader.GetTranslation().IsValid());
    const std::vector<Float4> results = device.Run(shader, draws, std::nullopt);
    for (size_t i = 0; i < draws.size(); ++i) {
      const Float4 expected = rex::test::Interpret(words, draws[i]);
      CAPTURE(draws[i].constants[0], expected, results[i]);
      for (u32 j = 0; j < 4; ++j) {
        CAPTURE(j);
        if (mask & (1 << j)) {
          CHECK(rex::test::SameFloat(expected[j], results[i][j]));
        } else {
          CHECK(results[i][j] == kKept[j]);
        }
      }
    }
  }
}

REX_TEST_CASE("SPIR-V cube map fetches ignore the z offset as the console does (T-CUBEOFFSETZ 1)",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetZGroups<SPIRVDraw>(), 0, 2);
}

REX_TEST_CASE("SPIR-V cube map fetches ignore the z offset as the console does (T-CUBEOFFSETZ 2)",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetZGroups<SPIRVDraw>(), 1, 2);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches with register gradients read the console's level (T-CUBEREGGRAD)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeRegisterGradientGroups<SPIRVDraw>());
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 1)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 0, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 2)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 1, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 3)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 2, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 4)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 3, 4);
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, unsigned",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  CheckGroups(device, std::span(groups).first(groups.size() / 4));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, signed",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  const size_t count = groups.size() / 4;
  CheckGroups(device, std::span(groups).subspan(count, count));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, biased",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  const size_t count = groups.size() / 4;
  CheckGroups(device, std::span(groups).subspan(2 * count, count));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, gamma",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  CheckGroups(device, std::span(groups).subspan(groups.size() / 4 * 3));
}

REX_TEST_CASE("SPIR-V layers outside stacked textures return the console's sign modes", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeStackedLayerBorderGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches read level 0 as the console does (T-BASEMAP)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches lock unnormalized coordinates to the level they read",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapLockedLevelGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches snap a volume to the slices of the level they read",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapSliceGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V getWeights returns the console's weights (T-GETWEIGHTS)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeGetWeightsGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V getWeights adds the offsets as the console does (T-WEIGHTOFFSET)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeWeightOffsetGroups<SPIRVDraw>());
}

REX_TEST_CASE(
    "SPIR-V getWeights of cube maps clamps to the face as the console does (T-WEIGHTCUBE)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeWeightCubeGroups<SPIRVDraw>());
}
