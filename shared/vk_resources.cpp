// GPU buffer and image creation helpers.

#include <vk_resources.h>

#include "vk_initializers.h"

AllocatedBuffer vkutil::createBuffer(VmaAllocator allocator, size_t allocSize, VkBufferUsageFlags usage,
                                     VmaAllocationCreateFlags allocFlags) {
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.pNext = nullptr;
    bufferInfo.size = allocSize;
    bufferInfo.usage = usage;

    VmaAllocationCreateInfo createInfo = {};
    createInfo.usage = VMA_MEMORY_USAGE_AUTO;
    createInfo.flags = allocFlags;

    AllocatedBuffer newBuffer = {};

    newBuffer.size = allocSize;

    VK_CHECK(vmaCreateBuffer(allocator, &bufferInfo, &createInfo, &newBuffer.buffer, &newBuffer.allocation,
                             &newBuffer.info));

    return newBuffer;
}

AllocatedImage vkutil::createImage(VkDevice device, VmaAllocator allocator, VkExtent3D size, VkFormat format,
                                   VkImageUsageFlags usage, bool hasMipMaps) {
    const uint32_t mipLevels =
        hasMipMaps ? static_cast<uint32_t>(std::floor(std::log2(std::max(size.width, size.height)))) + 1 : 1;
    return createImageWithMips(device, allocator, size, format, usage, mipLevels);
}

AllocatedImage vkutil::createImageWithMips(VkDevice device, VmaAllocator allocator, VkExtent3D size, VkFormat format,
                                           VkImageUsageFlags usage, uint32_t mipLevels) {
    AllocatedImage image = {};
    image.imageFormat = format;
    image.imageExtent = size;

    VkImageCreateInfo imgInfo = vkinit::imageCreateInfo(format, usage, size);
    imgInfo.mipLevels = mipLevels;

    VmaAllocationCreateInfo allocInfo = {};
    allocInfo.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    allocInfo.requiredFlags = VkMemoryPropertyFlags(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);

    VK_CHECK(vmaCreateImage(allocator, &imgInfo, &allocInfo, &image.image, &image.allocation, nullptr));

    VkImageAspectFlags aspectFlags = VK_IMAGE_ASPECT_COLOR_BIT;
    if (format == VK_FORMAT_D32_SFLOAT) {
        aspectFlags = VK_IMAGE_ASPECT_DEPTH_BIT;
    }

    VkImageViewCreateInfo viewInfo = vkinit::imageViewCreateInfo(format, image.image, aspectFlags);
    viewInfo.subresourceRange.levelCount = imgInfo.mipLevels;

    VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &image.imageView));

    return image;
}

void vkutil::applyAnisotropy(VkSamplerCreateInfo& info, float maxAnisotropy) {
    if (maxAnisotropy > 1.f && info.minFilter == VK_FILTER_LINEAR) {
        info.anisotropyEnable = VK_TRUE;
        info.maxAnisotropy = maxAnisotropy;
    }
}
