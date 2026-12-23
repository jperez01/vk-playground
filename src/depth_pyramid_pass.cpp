#include "depth_pyramid_pass.h"

#include <algorithm>
#include <bit>

#include <fmt/core.h>

#include <vk_descriptors.h>
#include <vk_images.h>
#include <vk_initializers.h>
#include <vk_pipelines.h>
#include <vk_resources.h>

namespace {

constexpr VkFormat pyramidFormat = VK_FORMAT_R32_SFLOAT;

uint32_t paddedAxis(uint32_t texels) { return std::bit_ceil(std::max(1u, texels)); }

// Mip count of a pyramid whose padded extent is `padded`: mip m is padded >> (m + 1), down to 1x1.
uint32_t pyramidMipCount(VkExtent2D padded) {
    const uint32_t log2Longest = std::bit_width(std::max(padded.width, padded.height)) - 1;
    return std::clamp(log2Longest, 1u, DepthPyramidPass::maxMips);
}

uint32_t groupCount(uint32_t texels) { return (texels + DepthPyramidPass::tileSize - 1) / DepthPyramidPass::tileSize; }

}  // namespace

void DepthPyramidPass::init(VkDevice device, PFN_vkCmdPushDescriptorSetKHR pushDescriptor) {
    pushDescriptor_ = pushDescriptor;

    DescriptorLayoutBuilder builder;
    builder.addBinding(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    builder.addBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, maxMips);
    descriptorLayout_ = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT, nullptr,
                                      VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUDepthPyramidPushConstants);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = vkinit::pipelineLayoutCreateInfo();
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout_));

    pipeline_ = vkutil::createComputePipeline(device, "hiz_pyramid.comp", pipelineLayout_);
}

void DepthPyramidPass::destroy(VkDevice device) {
    destroyTargets();
    vkDestroyPipeline(device, pipeline_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyDescriptorSetLayout(device, descriptorLayout_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
}

void DepthPyramidPass::destroyTargets() {
    for (Target& target : targets_) {
        for (VkImageView& view : target.views) {
            if (view != VK_NULL_HANDLE) {
                vkutil::deferDestroyImage(VK_NULL_HANDLE, view, VK_NULL_HANDLE);
                view = VK_NULL_HANDLE;
            }
        }
        target.image = {};
        target.mipCount = 0;
    }
    enabled_ = false;
}

void DepthPyramidPass::resize(VkDevice device, VmaAllocator allocator, VkExtent2D extent) {
    destroyTargets();
    const VkExtent2D padded{paddedAxis(extent.width), paddedAxis(extent.height)};
    if (padded.width > maxPaddedAxis || padded.height > maxPaddedAxis) {
        fmt::println(stderr, "Depth pyramid disabled: padded extent {}x{} exceeds {} per axis", padded.width,
                     padded.height, maxPaddedAxis);
        return;
    }

    const VkExtent3D mip0{std::max(1u, padded.width / 2), std::max(1u, padded.height / 2), 1};
    const uint32_t mipCount = pyramidMipCount(padded);
    for (Target& target : targets_) {
        target.mipCount = mipCount;
        target.image = vkutil::createImageWithMips(device, allocator, mip0, pyramidFormat,
                                                   VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, mipCount);
        for (uint32_t mip = 0; mip < mipCount; mip++) {
            VkImageViewCreateInfo viewInfo =
                vkinit::imageViewCreateInfo(pyramidFormat, target.image.image, VK_IMAGE_ASPECT_COLOR_BIT);
            viewInfo.subresourceRange.baseMipLevel = mip;
            VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &target.views[mip]));
        }
    }
    enabled_ = true;
}

void DepthPyramidPass::prepare(VkCommandBuffer cmd, uint32_t slot) {
    if (!enabled_) return;
    // Discard the old pyramid while ordering the previous use of this slot's pyramid before this frame's writes.
    vkutil::transitionImage(cmd, targets_[slot].image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT);
}

DepthPyramidBinding DepthPyramidPass::binding(uint32_t slot, VkExtent2D drawExtent) const {
    if (!enabled_) return {};
    const VkExtent2D padded{paddedAxis(drawExtent.width), paddedAxis(drawExtent.height)};
    return {.view = targets_[slot].image.imageView, .viewport = drawExtent, .mipCount = pyramidMipCount(padded)};
}

void DepthPyramidPass::record(VkCommandBuffer cmd, uint32_t slot, const AllocatedImage& depth, VkExtent2D drawExtent) {
    if (!enabled_) return;
    const Target& target = targets_[slot];

    // The depth image is sampled from compute until the dispatches below finish.
    vkutil::transitionImage(cmd, depth.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    const VkExtent2D padded{paddedAxis(drawExtent.width), paddedAxis(drawExtent.height)};
    GPUDepthPyramidPushConstants constants{};
    constants.viewportExtent = {drawExtent.width, drawExtent.height};
    constants.paddedExtent = {padded.width, padded.height};
    constants.mipCount = pyramidMipCount(padded);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);

    // Every storage slot needs a valid view. Slots past mipCount are never indexed; reuse the last real mip.
    const VkDescriptorImageInfo depthInfo{.sampler = VK_NULL_HANDLE,
                                          .imageView = depth.imageView,
                                          .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL};
    std::array<VkDescriptorImageInfo, maxMips> mipInfos;
    for (uint32_t mip = 0; mip < maxMips; mip++) {
        mipInfos[mip] = {.sampler = VK_NULL_HANDLE,
                         .imageView = target.views[std::min(mip, target.mipCount - 1)],
                         .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    }
    VkWriteDescriptorSet writes[2] = {
        vkinit::imageDescriptorWrite(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &depthInfo),
        vkinit::imageDescriptorWrite(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, mipInfos.data()),
    };
    writes[1].descriptorCount = maxMips;
    pushDescriptor_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 2, writes);

    // Pass 1: geometry depth -> mips 0..5, one group per 64x64 source tile.
    constants.baseMip = 0;
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
    vkCmdDispatch(cmd, groupCount(padded.width), groupCount(padded.height), 1);

    if (constants.mipCount > mipsPerPass) {
        // Pass 2 reads what pass 1 wrote.
        vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);

        // Pass 2: mip 5 -> mips 6..11. Mip 5 is at most 64x64 (maxPaddedAxis), so one group covers it.
        constants.baseMip = mipsPerPass;
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);
        vkCmdDispatch(cmd, 1, 1, 1);
    }

    vkutil::transitionImage(
        cmd, depth.image, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_NONE,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
        VK_IMAGE_ASPECT_DEPTH_BIT);
}
