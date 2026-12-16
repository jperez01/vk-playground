// Depth pyramid: a reversed-Z min-depth mip chain built from the geometry depth. Mip 0 is half the depth image padded
// up to a power of two per axis; each axis stops shrinking at one texel. Pass 1 reduces 64x64 depth tiles into mips
// 0..5, pass 2 (one group) reduces mip 5 into mips 6..11. Each frame slot owns its own pyramid.

#pragma once

#include <vk_types.h>

#include "frame_overlap.h"

#include <array>

class DepthPyramidPass {
public:
    static constexpr uint32_t maxMips = 12;     // matches MaxPyramidMips in the shader
    static constexpr uint32_t tileSize = 64;    // source texels per group axis in one pass
    static constexpr uint32_t mipsPerPass = 6;  // log2(tileSize)
    static constexpr uint32_t maxPaddedAxis = 4096;  // one group of pass 2 covers mip 5 up to 64x64

    // Creates the compute pipeline. `pushDescriptor` is vkCmdPushDescriptorSetKHR.
    void init(VkDevice device, PFN_vkCmdPushDescriptorSetKHR pushDescriptor);
    // The GPU must be idle.
    void destroy(VkDevice device);

    // (Re)creates every slot's pyramid for a depth image of `extent`; the old ones are retired through the deletion
    // queue. When the padded extent exceeds `maxPaddedAxis` the pass stays disabled.
    void resize(VkDevice device, VmaAllocator allocator, VkExtent2D extent);

    // Builds the current slot's pyramid from `depth`, which must be in DEPTH_ATTACHMENT_OPTIMAL with the geometry pass's
    // writes complete and hold `drawExtent` valid texels. Leaves the depth image in DEPTH_STENCIL_READ_ONLY_OPTIMAL and
    // the pyramid in GENERAL; the pyramid's consumer adds its own compute-write to read barrier.
    void record(VkCommandBuffer cmd, uint32_t slot, const AllocatedImage& depth, VkExtent2D drawExtent);

    bool enabled() const { return enabled_; }

private:
    struct Target {
        AllocatedImage image;
        std::array<VkImageView, maxMips> views {};  // one single-mip view per level
        uint32_t mipCount { 0 };
    };

    void destroyTargets();

    PFN_vkCmdPushDescriptorSetKHR pushDescriptor_ { nullptr };
    std::array<Target, FRAME_OVERLAP> targets_ {};
    bool enabled_ { false };
    VkPipeline pipeline_ { VK_NULL_HANDLE };
    VkPipelineLayout pipelineLayout_ { VK_NULL_HANDLE };
    VkDescriptorSetLayout descriptorLayout_ { VK_NULL_HANDLE };
};
