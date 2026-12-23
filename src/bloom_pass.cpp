#include "bloom_pass.h"

#include <algorithm>
#include <cmath>

#include <vk_descriptors.h>
#include <vk_images.h>
#include <vk_initializers.h>
#include <vk_pipelines.h>
#include <vk_resources.h>

void BloomPass::init(VkDevice device, PFN_vkCmdPushDescriptorSetKHR pushDescriptor) {
    pushDescriptor_ = pushDescriptor;

    VkSamplerCreateInfo samplerInfo{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    VK_CHECK(vkCreateSampler(device, &samplerInfo, nullptr, &sampler_));

    // Both bindings are pushed per dispatch: the source mip and the destination mip.
    DescriptorLayoutBuilder builder;
    builder.addBinding(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    builder.addBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    descriptorLayout_ = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT, nullptr,
                                      VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUBloomPushConstants);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo = vkinit::pipelineLayoutCreateInfo();
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &descriptorLayout_;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &pipelineLayout_));

    pipeline_ = vkutil::createComputePipeline(device, "bloom.comp", pipelineLayout_);
}

void BloomPass::destroy(VkDevice device) {
    destroyTargets();
    vkDestroyPipeline(device, pipeline_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyDescriptorSetLayout(device, descriptorLayout_, nullptr);
    vkDestroySampler(device, sampler_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
}

void BloomPass::destroyTargets() {
    for (VkImageView& view : views_) {
        if (view != VK_NULL_HANDLE) {
            vkutil::deferDestroyImage(VK_NULL_HANDLE, view, VK_NULL_HANDLE);
            view = VK_NULL_HANDLE;
        }
    }
    image_ = {};
    mipCount_ = 0;
}

void BloomPass::resize(VkDevice device, VmaAllocator allocator, VkExtent2D extent) {
    destroyTargets();
    const uint32_t width = std::max(1u, extent.width / 2);
    const uint32_t height = std::max(1u, extent.height / 2);
    mipCount_ = std::min<uint32_t>(
        maxMips, 1 + static_cast<uint32_t>(std::floor(std::log2(static_cast<float>(std::min(width, height))))));
    image_ = vkutil::createImageWithMips(device, allocator, VkExtent3D{width, height, 1}, VK_FORMAT_R16G16B16A16_SFLOAT,
                                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, mipCount_);
    for (uint32_t mip = 0; mip < mipCount_; mip++) {
        VkImageViewCreateInfo viewInfo =
            vkinit::imageViewCreateInfo(VK_FORMAT_R16G16B16A16_SFLOAT, image_.image, VK_IMAGE_ASPECT_COLOR_BIT);
        viewInfo.subresourceRange.baseMipLevel = mip;
        VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &views_[mip]));
    }
}

VkExtent2D BloomPass::allocatedExtent(uint32_t mip) const {
    return {std::max(1u, image_.imageExtent.width >> mip), std::max(1u, image_.imageExtent.height >> mip)};
}

VkExtent2D BloomPass::validExtent(uint32_t mip, VkExtent2D drawExtent) const {
    VkExtent2D extent{std::max(1u, drawExtent.width / 2), std::max(1u, drawExtent.height / 2)};
    for (uint32_t i = 0; i < mip; i++) {
        extent = {std::max(1u, extent.width / 2), std::max(1u, extent.height / 2)};
    }
    return extent;
}

glm::vec2 BloomPass::uvPerTexel(VkExtent2D drawExtent) const {
    const VkExtent2D valid = validExtent(0, drawExtent);
    const VkExtent2D allocated = allocatedExtent(0);
    return {
        static_cast<float>(valid.width) / static_cast<float>(allocated.width) / static_cast<float>(drawExtent.width),
        static_cast<float>(valid.height) / static_cast<float>(allocated.height) /
            static_cast<float>(drawExtent.height)};
}

void BloomPass::record(VkCommandBuffer cmd, const AllocatedImage& source, VkExtent2D drawExtent,
                       const BloomSettings& settings) {
    vkutil::transitionImage(cmd, image_.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT);
    if (!settings.active()) return;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    // Fills `destination` (its valid region) from `source` (its valid region, inside its allocation).
    auto dispatch = [&](VkImageView sourceView, VkExtent2D sourceValid, VkExtent2D sourceAllocated,
                        VkImageView destinationView, VkExtent2D destinationValid, uint32_t mode) {
        GPUBloomPushConstants constants{};
        constants.srcScaleX = static_cast<float>(sourceValid.width) / static_cast<float>(sourceAllocated.width);
        constants.srcScaleY = static_cast<float>(sourceValid.height) / static_cast<float>(sourceAllocated.height);
        constants.dstWidth = destinationValid.width;
        constants.dstHeight = destinationValid.height;
        constants.threshold = settings.threshold;
        constants.mode = mode;
        vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);

        const VkDescriptorImageInfo sourceInfo{
            .sampler = sampler_, .imageView = sourceView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        const VkDescriptorImageInfo destinationInfo{
            .sampler = VK_NULL_HANDLE, .imageView = destinationView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet writes[2] = {
            vkinit::imageDescriptorWrite(0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &sourceInfo),
            vkinit::imageDescriptorWrite(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &destinationInfo),
        };
        pushDescriptor_(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 2, writes);
        vkCmdDispatch(cmd, (destinationValid.width + 7) / 8, (destinationValid.height + 7) / 8, 1);
        // Every dispatch reads what the previous one wrote.
        vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
    };

    dispatch(source.imageView, drawExtent, VkExtent2D{source.imageExtent.width, source.imageExtent.height}, views_[0],
             validExtent(0, drawExtent), BLOOM_MODE_PREFILTER);
    for (uint32_t mip = 1; mip < mipCount_; mip++) {
        dispatch(views_[mip - 1], validExtent(mip - 1, drawExtent), allocatedExtent(mip - 1), views_[mip],
                 validExtent(mip, drawExtent), BLOOM_MODE_DOWN);
    }
    for (uint32_t mip = mipCount_ - 1; mip-- > 0;) {
        dispatch(views_[mip + 1], validExtent(mip + 1, drawExtent), allocatedExtent(mip + 1), views_[mip],
                 validExtent(mip, drawExtent), BLOOM_MODE_UP);
    }
}
