#pragma once

#include <vector>
#include <vk_types.h>
#include <deque>
#include <span>

struct DescriptorLayoutBuilder {

    std::vector<VkDescriptorSetLayoutBinding> bindings;

    void addBinding(uint32_t binding, VkDescriptorType type, uint32_t count = 1);
    void clear();
    VkDescriptorSetLayout build(VkDevice device, VkShaderStageFlags shaderStages, void* pNext = nullptr, VkDescriptorSetLayoutCreateFlags flags = 0);
};
struct DescriptorAllocator {

    struct PoolSizeRatio{
		VkDescriptorType type;
		float ratio;
    };

    VkDescriptorPool pool;

    void initPool(VkDevice device, uint32_t maxSets, std::span<PoolSizeRatio> poolRatios);
    void clearDescriptors(VkDevice device);
    void destroyPool(VkDevice device);

    VkDescriptorSet allocate(VkDevice device, VkDescriptorSetLayout layout);
};

namespace vkutil {
// Points `binding` of `set` at the first `range` bytes of `buffer` with the given descriptor type.
void writeBuffer(VkDevice device, VkDescriptorSet set, uint32_t binding, VkDescriptorType type,
    VkBuffer buffer, VkDeviceSize range = VK_WHOLE_SIZE);
}
