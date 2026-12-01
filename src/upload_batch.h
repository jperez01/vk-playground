// Records GPU uploads (meshes, textures) into the upload context's command buffer
// and submits them together with a single wait. Staging buffers live until the submit completes.

#pragma once

#include <vk_types.h>

#include <span>
#include <vector>

// Vulkan objects an UploadBatch records and submits with. Owned by VulkanEngine.
struct UploadContext {
    VkDevice device { VK_NULL_HANDLE };
    VmaAllocator allocator { VK_NULL_HANDLE };
    VkQueue queue { VK_NULL_HANDLE };
    VkCommandPool commandPool { VK_NULL_HANDLE };
    VkCommandBuffer commandBuffer { VK_NULL_HANDLE };
    VkFence fence { VK_NULL_HANDLE };
    bool batchOpen { false };
};

class UploadBatch {
public:
    explicit UploadBatch(UploadContext& context);
    ~UploadBatch();
    UploadBatch(const UploadBatch&) = delete;
    UploadBatch& operator=(const UploadBatch&) = delete;

    GPUMeshBuffers uploadMesh(std::span<uint32_t> indices, std::span<Vertex> vertices);
    // Copies `size` bytes into the start of `dst` (needs TRANSFER_DST usage) and makes them visible to shader storage reads.
    void uploadBuffer(VkBuffer dst, const void* data, size_t size);
    AllocatedImage uploadImage(void* data, VkExtent3D size, VkFormat format, VkImageUsageFlags usage, bool mipmapped);

    // One level of a pre-built mip chain inside the buffer passed to uploadImageMips.
    struct MipRegion {
        size_t bufferOffset; // multiple of the format's block size in bytes
        uint32_t width;
        uint32_t height;
    };
    // Uploads `mips` (largest first) of a block-compressed image as stored; no mip generation.
    AllocatedImage uploadImageMips(const void* data, size_t dataSize, VkFormat format, VkImageUsageFlags usage, std::span<const MipRegion> mips);
    void submitAndWait();

private:
    UploadContext& context;
    VkCommandBuffer cmd;
    std::vector<AllocatedBuffer> stagingBuffers;
    bool submitted { false };
};
