#include "upload_batch.h"

#include "vk_images.h"
#include "vk_initializers.h"
#include <vk_resources.h>

#include <cassert>

UploadBatch::UploadBatch(UploadContext& context) : context(context), cmd(context.commandBuffer)
{
    assert(!context.batchOpen);
    context.batchOpen = true;

    VK_CHECK(vkResetFences(context.device, 1, &context.fence));
    VK_CHECK(vkResetCommandBuffer(cmd, 0));

    VkCommandBufferBeginInfo cmdBeginInfo = vkinit::commandBufferBeginInfo(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
    VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));
}

UploadBatch::~UploadBatch()
{
    if (!submitted) {
        submitAndWait();
    }
}

GPUMeshBuffers UploadBatch::uploadMesh(std::span<uint32_t> indices, std::span<Vertex> vertices)
{
    const size_t vertexBufferSize = vertices.size() * sizeof(Vertex);
    const size_t indexBufferSize = indices.size() * sizeof(uint32_t);

    GPUMeshBuffers newSurface;

    newSurface.vertexBuffer = vkutil::createBuffer(context.allocator, vertexBufferSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);

    VkBufferDeviceAddressInfo deviceAdressInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,.buffer = newSurface.vertexBuffer.buffer};
    newSurface.vertexBufferAddress = vkGetBufferDeviceAddress(context.device, &deviceAdressInfo);

    newSurface.indexBuffer = vkutil::createBuffer(context.allocator, indexBufferSize, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    AllocatedBuffer staging = vkutil::createBuffer(context.allocator, vertexBufferSize + indexBufferSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);

    void* data = staging.info.pMappedData;

    // copy vertex buffer
    memcpy(data, vertices.data(), vertexBufferSize);
    // copy index buffer
    memcpy((char*)data + vertexBufferSize, indices.data(), indexBufferSize);
    VK_CHECK(vmaFlushAllocation(context.allocator, staging.allocation, 0, VK_WHOLE_SIZE));

    VkBufferCopy vertexCopy { 0 };
    vertexCopy.dstOffset = 0;
    vertexCopy.srcOffset = 0;
    vertexCopy.size = vertexBufferSize;

    vkCmdCopyBuffer(cmd, staging.buffer, newSurface.vertexBuffer.buffer, 1, &vertexCopy);

    VkBufferCopy indexCopy { 0 };
    indexCopy.dstOffset = 0;
    indexCopy.srcOffset = vertexBufferSize;
    indexCopy.size = indexBufferSize;

    vkCmdCopyBuffer(cmd, staging.buffer, newSurface.indexBuffer.buffer, 1, &indexCopy);

    // The fence retires staging memory on the host; device consumers still need
    // transfer writes made visible to index fetch and vertex pulling.
    vkutil::memoryBarrier(cmd,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
        VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

    stagingBuffers.push_back(std::move(staging));

    return newSurface;
}

void UploadBatch::uploadBuffer(VkBuffer dst, const void* data, size_t size)
{
    AllocatedBuffer staging = vkutil::createBuffer(context.allocator, size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
    memcpy(staging.info.pMappedData, data, size);
    VK_CHECK(vmaFlushAllocation(context.allocator, staging.allocation, 0, VK_WHOLE_SIZE));

    VkBufferCopy copy{ 0, 0, size };
    vkCmdCopyBuffer(cmd, staging.buffer, dst, 1, &copy);

    // The fence retires staging memory; later submissions need the write visible to shader storage reads.
    vkutil::memoryBarrier(cmd,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

    stagingBuffers.push_back(std::move(staging));
}

AllocatedImage UploadBatch::uploadImage(void* data, VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped)
{
    size_t data_size = size.depth * size.width * size.height * 4;
    AllocatedBuffer uploadbuffer = vkutil::createBuffer(context.allocator, data_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);

    memcpy(uploadbuffer.info.pMappedData, data, data_size);
    VK_CHECK(vmaFlushAllocation(context.allocator, uploadbuffer.allocation, 0, VK_WHOLE_SIZE));

    AllocatedImage new_image = vkutil::createImage(context.device, context.allocator, size, format, usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, mipmapped);

    vkutil::transitionImageForTransferDst(cmd, new_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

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

    if (mipmapped) {
        vkutil::generateMipmaps(cmd, new_image.image, VkExtent2D{new_image.imageExtent.width, new_image.imageExtent.height});
    } else {
        vkutil::transitionImageForShaderSampling(cmd, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    stagingBuffers.push_back(std::move(uploadbuffer));
    return new_image;
}

AllocatedImage UploadBatch::uploadImageMips(const void* data, size_t dataSize, VkFormat format, VkImageUsageFlags usage, std::span<const MipRegion> mips)
{
    assert(!mips.empty());
    AllocatedBuffer uploadbuffer = vkutil::createBuffer(context.allocator, dataSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
    memcpy(uploadbuffer.info.pMappedData, data, dataSize);
    VK_CHECK(vmaFlushAllocation(context.allocator, uploadbuffer.allocation, 0, VK_WHOLE_SIZE));

    const VkExtent3D size { mips[0].width, mips[0].height, 1 };
    AllocatedImage new_image = vkutil::createImageWithMips(context.device, context.allocator, size, format,
        usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT, static_cast<uint32_t>(mips.size()));

    vkutil::transitionImageForTransferDst(cmd, new_image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);

    std::vector<VkBufferImageCopy> regions(mips.size());
    for (uint32_t level = 0; level < mips.size(); level++) {
        VkBufferImageCopy& region = regions[level];
        region = {};
        region.bufferOffset = mips[level].bufferOffset;
        region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        region.imageSubresource.mipLevel = level;
        region.imageSubresource.baseArrayLayer = 0;
        region.imageSubresource.layerCount = 1;
        region.imageExtent = { mips[level].width, mips[level].height, 1 };
    }
    vkCmdCopyBufferToImage(cmd, uploadbuffer.buffer, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        static_cast<uint32_t>(regions.size()), regions.data());

    vkutil::transitionImageForShaderSampling(cmd, new_image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

    stagingBuffers.push_back(std::move(uploadbuffer));
    return new_image;
}

void UploadBatch::submitAndWait()
{
    VK_CHECK(vkEndCommandBuffer(cmd));

    VkCommandBufferSubmitInfo cmdinfo = vkinit::commandBufferSubmitInfo(cmd);
    VkSubmitInfo2 submit = vkinit::submitInfo(&cmdinfo, nullptr, nullptr);

    VK_CHECK(vkQueueSubmit2(context.queue, 1, &submit, context.fence));
    VK_CHECK(vkWaitForFences(context.device, 1, &context.fence, true, UINT64_MAX));

    submitted = true;
    context.batchOpen = false;
    stagingBuffers.clear();
}
