// Bloom: a half-resolution mip chain built from the HDR draw image (bright-pass and 13-tap downsample, then a tent
// upsample that adds each level into the next larger one). Mip 0 is sampled by the tonemap pass.

#pragma once

#include <vk_types.h>

#include <array>

struct BloomSettings {
    bool enabled { true };
    float intensity { 0.1f };    // bloom added to the HDR color before tone mapping
    float threshold { 1.0f };    // scene-linear brightness above which pixels glow
    bool active() const { return enabled && intensity > 0.f; }
};

class BloomPass {
public:
    // Creates the sampler and the compute pipeline. `pushDescriptor` is vkCmdPushDescriptorSetKHR.
    void init(VkDevice device, PFN_vkCmdPushDescriptorSetKHR pushDescriptor);
    // The GPU must be idle.
    void destroy(VkDevice device);

    // (Re)creates the half-resolution mip chain for a draw image of `extent`; the old one is retired through the
    // deletion queue.
    void resize(VkDevice device, VmaAllocator allocator, VkExtent2D extent);

    // Transitions the bloom image and, when `settings.active()`, builds the chain from `source`, which must be in
    // GENERAL layout and hold `drawExtent` valid texels. The image is transitioned even when bloom is off because the
    // tonemap pass always binds it.
    void record(VkCommandBuffer cmd, const AllocatedImage& source, VkExtent2D drawExtent, const BloomSettings& settings);

    VkImageView outputView() const { return views_[0]; }
    VkSampler sampler() const { return sampler_; }
    // Bloom uv per draw-extent texel, so the tonemap pass can sample mip 0 at full-resolution pixel centers.
    glm::vec2 uvPerTexel(VkExtent2D drawExtent) const;

private:
    static constexpr uint32_t maxMips = 6;

    // Size of the part of `mip` that holds the draw image (the image is allocated for the whole window), and the
    // size it was allocated with.
    VkExtent2D validExtent(uint32_t mip, VkExtent2D drawExtent) const;
    VkExtent2D allocatedExtent(uint32_t mip) const;
    void destroyTargets();

    PFN_vkCmdPushDescriptorSetKHR pushDescriptor_ { nullptr };
    AllocatedImage image_;                       // half resolution, `mipCount_` mips
    std::array<VkImageView, maxMips> views_ {};  // one single-mip view per level
    uint32_t mipCount_ { 0 };
    VkSampler sampler_ { VK_NULL_HANDLE };
    VkPipeline pipeline_ { VK_NULL_HANDLE };
    VkPipelineLayout pipelineLayout_ { VK_NULL_HANDLE };
    VkDescriptorSetLayout descriptorLayout_ { VK_NULL_HANDLE };
};
