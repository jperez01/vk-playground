// Core GPU resource types (RAII buffers/images), GPU structs, vertex/material layouts and mesh buffers.
#pragma once

#include <cstdint>
#include <cstddef>

#include <vulkan/vulkan.h>
#include <vulkan/vk_enum_string_helper.h>
#include <vk_mem_alloc.h>

#include <fmt/core.h>

#include "../shaders/gpu_shared.h"



// forward declarations for RAII cleanup (defined in vk_deletion_queue.cpp)
namespace vkutil {
    void deferDestroyBuffer(VkBuffer buffer, VmaAllocation allocation);
    void deferDestroyImage(VkImage image, VkImageView view, VmaAllocation allocation);
}

// we will add our main reusable types here
struct AllocatedImage {
    VkImage image { VK_NULL_HANDLE };
    VkImageView imageView { VK_NULL_HANDLE };
    VmaAllocation allocation { VK_NULL_HANDLE };
    VkExtent3D imageExtent { 0, 0, 0 };
    VkFormat imageFormat { VK_FORMAT_UNDEFINED };

    AllocatedImage() = default;
    ~AllocatedImage() {
        if (image != VK_NULL_HANDLE || imageView != VK_NULL_HANDLE || allocation != VK_NULL_HANDLE) {
            vkutil::deferDestroyImage(image, imageView, allocation);
        }
    }

    AllocatedImage(const AllocatedImage&) = delete;
    AllocatedImage& operator=(const AllocatedImage&) = delete;

    AllocatedImage(AllocatedImage&& other) noexcept : image(other.image), imageView(other.imageView), allocation(other.allocation), imageExtent(other.imageExtent), imageFormat(other.imageFormat) {
        other.image = VK_NULL_HANDLE;
        other.imageView = VK_NULL_HANDLE;
        other.allocation = VK_NULL_HANDLE;
    }
    AllocatedImage& operator=(AllocatedImage&& other) noexcept {
        if (this != &other) {
            if (image != VK_NULL_HANDLE || imageView != VK_NULL_HANDLE || allocation != VK_NULL_HANDLE) {
                vkutil::deferDestroyImage(image, imageView, allocation);
            }
            image = other.image;
            imageView = other.imageView;
            allocation = other.allocation;
            imageExtent = other.imageExtent;
            imageFormat = other.imageFormat;
            
            other.image = VK_NULL_HANDLE;
            other.imageView = VK_NULL_HANDLE;
            other.allocation = VK_NULL_HANDLE;
        }
        return *this;
    }
};

struct AllocatedBuffer {
    VkBuffer buffer { VK_NULL_HANDLE };
    VmaAllocation allocation { VK_NULL_HANDLE };
    VkDeviceSize size {0}; // Requested size; info.size may be larger (VMA padding).
	VmaAllocationInfo info {};

    AllocatedBuffer() = default;
    ~AllocatedBuffer() {
        if (buffer != VK_NULL_HANDLE || allocation != VK_NULL_HANDLE) {
            vkutil::deferDestroyBuffer(buffer, allocation);
        }
    }

    AllocatedBuffer(const AllocatedBuffer&) = delete;
    AllocatedBuffer& operator=(const AllocatedBuffer&) = delete;

    AllocatedBuffer(AllocatedBuffer&& other) noexcept : buffer(other.buffer), allocation(other.allocation), size(other.size), info(other.info) {
        other.buffer = VK_NULL_HANDLE;
        other.allocation = VK_NULL_HANDLE;
    }
    AllocatedBuffer& operator=(AllocatedBuffer&& other) noexcept {
        if (this != &other) {
            if (buffer != VK_NULL_HANDLE || allocation != VK_NULL_HANDLE) {
                vkutil::deferDestroyBuffer(buffer, allocation);
            }
            buffer = other.buffer;
            allocation = other.allocation;
            size = other.size;
            info = other.info;
            
            other.buffer = VK_NULL_HANDLE;
            other.allocation = VK_NULL_HANDLE;
        }
        return *this;
    }
};

enum class MaterialPass :uint8_t {
    MainColor,
    Transparent,
    Other
};
struct MaterialPipeline {
	VkPipeline pipeline;
	VkPipelineLayout layout;
};
struct MaterialInstance {
    MaterialPipeline* pipeline;
    VkDeviceAddress materialBuffer;
    MaterialPass passType;
};

// holds the resources needed for a mesh
struct GPUMeshBuffers {

    AllocatedBuffer indexBuffer;
    AllocatedBuffer vertexBuffer;
    VkDeviceAddress vertexBufferAddress;
};

// GPU frustum culling structs (GPUCullData, GPUCullWorkItem, GPUCullPushConstants) are defined once in
// shaders/gpu_shared.h, which the Slang cull shader also includes. Their sizes are asserted here.
static_assert(sizeof(GPUCullData) == 32, "GPUCullData must stay 32 bytes; see gpu_shared.h");
static_assert(sizeof(GPUCullWorkItem) == 16, "four uints");
static_assert(sizeof(GPUCullPushConstants) == 48, "four uints, two uint2, four uints");

// Counters the culling shader accumulates with atomics, one set per frame slot.
// The CPU reads them back after that slot's timeline wait, so stats lag the current frame.
struct GPUCullStats {
    uint32_t visibleSurfaces;
    uint32_t visibleTriangles;
    uint32_t lateSurfaces; // opaque surfaces only the late pass drew
    uint32_t occludedSurfaces; // in the frustum, hidden by the depth pyramid
};
static_assert(sizeof(GPUCullStats) == 16, "must match the four uints of cullStats in frustum_cull_comp.slang");
static_assert(sizeof(VkDrawIndexedIndirectCommand) == 20, "indirect record is five 32-bit fields; the shader assumes this");

#define VK_CHECK(x)                                                     \
    do {                                                                \
        VkResult err = x;                                               \
        if (err) {                                                      \
             fmt::print("Detected Vulkan error: {}", string_VkResult(err)); \
            abort();                                                    \
        }                                                               \
    } while (0)
