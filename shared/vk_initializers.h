// Helpers that fill in common Vulkan create-info structs.

#pragma once

#include <vk_types.h>

namespace vkinit {
VkCommandPoolCreateInfo commandPoolCreateInfo(uint32_t queueFamilyIndex, VkCommandPoolCreateFlags flags = 0);
VkCommandBufferAllocateInfo commandBufferAllocateInfo(VkCommandPool pool, uint32_t count = 1);

VkCommandBufferBeginInfo commandBufferBeginInfo(VkCommandBufferUsageFlags flags = 0);
VkCommandBufferSubmitInfo commandBufferSubmitInfo(VkCommandBuffer cmd);

VkFenceCreateInfo fenceCreateInfo(VkFenceCreateFlags flags = 0);

VkSemaphoreCreateInfo semaphoreCreateInfo(VkSemaphoreCreateFlags flags = 0);

VkSubmitInfo2 submitInfo(VkCommandBufferSubmitInfo* cmd, VkSemaphoreSubmitInfo* signalSemaphoreInfo,
                         VkSemaphoreSubmitInfo* waitSemaphoreInfo);
VkSubmitInfo2 submitInfo(VkCommandBufferSubmitInfo* cmd, uint32_t signalSemaphoreInfoCount,
                         VkSemaphoreSubmitInfo* signalSemaphoreInfo, uint32_t waitSemaphoreInfoCount,
                         VkSemaphoreSubmitInfo* waitSemaphoreInfo);
VkPresentInfoKHR presentInfo();

VkRenderingAttachmentInfo attachmentInfo(VkImageView view, VkClearValue* clear,
                                         VkImageLayout layout /*= VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL*/);

VkRenderingAttachmentInfo depthAttachmentInfo(VkImageView view,
                                              VkImageLayout layout /*= VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL*/);

VkRenderingInfo renderingInfo(VkExtent2D renderExtent, VkRenderingAttachmentInfo* colorAttachment,
                              VkRenderingAttachmentInfo* depthAttachment);

VkImageSubresourceRange imageSubresourceRange(VkImageAspectFlags aspectMask);

VkSemaphoreSubmitInfo semaphoreSubmitInfo(VkPipelineStageFlags2 stageMask, VkSemaphore semaphore);

VkImageCreateInfo imageCreateInfo(VkFormat format, VkImageUsageFlags usageFlags, VkExtent3D extent);
VkImageViewCreateInfo imageViewCreateInfo(VkFormat format, VkImage image, VkImageAspectFlags aspectFlags);
VkPipelineLayoutCreateInfo pipelineLayoutCreateInfo();
VkPipelineShaderStageCreateInfo pipelineShaderStageCreateInfo(VkShaderStageFlagBits stage, VkShaderModule shaderModule,
                                                              const char* entry = "main");

// One image descriptor write for `binding`, for push descriptors (no destination set). `info` must outlive the call
// that consumes the write.
VkWriteDescriptorSet imageDescriptorWrite(uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* info);
}  // namespace vkinit
