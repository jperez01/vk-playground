// Core GPU resource types (RAII buffers/images), GPU structs, vertex/material layouts and mesh buffers.
#pragma once

#include <cstdint>
#include <cstddef>

#include <vulkan/vulkan.h>
#include <vulkan/vk_enum_string_helper.h>
#include <vk_mem_alloc.h>

#include <fmt/core.h>

#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>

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
    VmaAllocationInfo info {};

    AllocatedBuffer() = default;
    ~AllocatedBuffer() {
        if (buffer != VK_NULL_HANDLE || allocation != VK_NULL_HANDLE) {
            vkutil::deferDestroyBuffer(buffer, allocation);
        }
    }

    AllocatedBuffer(const AllocatedBuffer&) = delete;
    AllocatedBuffer& operator=(const AllocatedBuffer&) = delete;

    AllocatedBuffer(AllocatedBuffer&& other) noexcept : buffer(other.buffer), allocation(other.allocation), info(other.info) {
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
            info = other.info;
            
            other.buffer = VK_NULL_HANDLE;
            other.allocation = VK_NULL_HANDLE;
        }
        return *this;
    }
};

struct GPUGLTFMaterial {
    glm::vec4 colorFactors;
    glm::vec4 metal_rough_factors;
    int colorTexID;
    int metalRoughTexID;
    int padding[2];
};


struct GPUSceneData {
    glm::mat4 view;
    glm::mat4 proj;
    glm::mat4 viewproj;
    glm::vec4 ambientColor;
    glm::vec4 sunlightDirection = {1.0f, -0.5f, -1.0f, 0.0f}; // w for sun power
    glm::vec4 sunlightColor = {1.0f, 1.0f, 1.0f, 0.0f};
    glm::vec4 frustumPlanes[6]; // xyz: inward normal, w: offset; learning::extractFrustumPlanes(viewproj) order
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
struct Vertex {

	glm::vec3 position;
	float uv_x;
	glm::vec3 normal;
	float uv_y;
	glm::vec4 color;
};

// holds the resources needed for a mesh
struct GPUMeshBuffers {

    AllocatedBuffer indexBuffer;
    AllocatedBuffer vertexBuffer;
    VkDeviceAddress vertexBufferAddress;
};

// Per-surface data read by the mesh vertex/fragment shaders. Mirrors ObjectData in shaders/basic.slang.
// Indexed by the draw's firstInstance, which is the surface's object id in the persistent object table.
struct GPUObjectData {
    glm::mat4 worldMatrix;
    glm::mat4 normalMatrix; // transpose(inverse(worldMatrix))
    VkDeviceAddress vertexBuffer;
    VkDeviceAddress materialBuffer;
};
static_assert(sizeof(GPUObjectData) == 144, "must match the ObjectData stride in basic.slang");

// GPU frustum culling structs (GPUCullData, GPUCullWorkItem, GPUCullPushConstants) are defined once in
// shaders/gpu_shared.h, which the Slang cull shader also includes. Their sizes are asserted here.
static_assert(sizeof(GPUCullData) == 32, "GPUCullData must stay 32 bytes; see gpu_shared.h");
static_assert(sizeof(GPUCullWorkItem) == 16, "four uints");
static_assert(sizeof(GPUCullPushConstants) == 16, "four uints");

// Counters the culling shader accumulates with atomics, one pair per frame slot.
// The CPU reads them back after that slot's timeline wait, so stats lag the current frame.
struct GPUCullStats {
    uint32_t visibleSurfaces;
    uint32_t visibleTriangles;
};
static_assert(sizeof(GPUCullStats) == 8, "must match the two uints of cullStats in frustum_cull_comp.slang");
static_assert(sizeof(VkDrawIndexedIndirectCommand) == 20, "indirect record is five 32-bit fields; the shader assumes this");

#define VK_CHECK(x)                                                     \
    do {                                                                \
        VkResult err = x;                                               \
        if (err) {                                                      \
             fmt::print("Detected Vulkan error: {}", string_VkResult(err)); \
            abort();                                                    \
        }                                                               \
    } while (0)
