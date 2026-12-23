#include "upload_batch.h"

#include "vk_images.h"
#include "vk_initializers.h"
#include <vk_resources.h>

#include <cassert>

UploadBatch::UploadBatch(UploadContext& context) : context(context), cmd(context.commandBuffer) {
    assert(!context.batchOpen);
    context.batchOpen = true;

    VK_CHECK(vkResetFences(context.device, 1, &context.fence));
    VK_CHECK(vkResetCommandBuffer(cmd, 0));

    VkCommandBufferBeginInfo cmdBeginInfo = vkinit::commandBufferBeginInfo(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));
}

UploadBatch::~UploadBatch() {
    if (!submitted) {
        submitAndWait();
    }
}

AllocatedImage UploadBatch::uploadImage(void* data, VkExtent3D size, VkFormat format, VkImageUsageFlags usage) {
    size_t data_size = size.depth * size.width * size.height * 4;
    AllocatedBuffer uploadbuffer =
        vkutil::createBuffer(context.allocator, data_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);

    memcpy(uploadbuffer.info.pMappedData, data, data_size);
    VK_CHECK(vmaFlushAllocation(context.allocator, uploadbuffer.allocation, 0, VK_WHOLE_SIZE));

    AllocatedImage new_image = vkutil::createImage(context.device, context.allocator, size, format,
                                                   usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, false);

    vkutil::transitionImageForTransferDst(cmd, new_image.image, VK_IMAGE_LAYOUT_UNDEFINED,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    VkBufferImageCopy copyRegion = {};
    copyRegion.bufferOffset = 0;
    copyRegion.bufferRowLength = 0;
    copyRegion.bufferImageHeight = 0;

    copyRegion.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    copyRegion.imageSubresource.mipLevel = 0;
    copyRegion.imageSubresource.baseArrayLayer = 0;
    copyRegion.imageSubresource.layerCount = 1;
    copyRegion.imageExtent = size;

    // copy the buffer into the image
    vkCmdCopyBufferToImage(cmd, uploadbuffer.buffer, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &copyRegion);

    vkutil::transitionImageForShaderSampling(cmd, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    stagingBuffers.push_back(std::move(uploadbuffer));
    return new_image;
}

void UploadBatch::submitAndWait() {
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkCommandBufferSubmitInfo cmdinfo = vkinit::commandBufferSubmitInfo(cmd);
    VkSubmitInfo2 submit = vkinit::submitInfo(&cmdinfo, nullptr, nullptr);

    VK_CHECK(vkQueueSubmit2(context.queue, 1, &submit, context.fence));
    VK_CHECK(vkWaitForFences(context.device, 1, &context.fence, true, UINT64_MAX));

    submitted = true;
    context.batchOpen = false;
    stagingBuffers.clear();
}
