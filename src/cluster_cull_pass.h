// Fills one light list per view cluster (see cluster_cull_comp.slang).

#pragma once

#include <vk_types.h>

class ClusterCullPass {
public:
    // `globalLayout` is the global (mesh) descriptor set layout, which must be visible to compute.
    void init(VkDevice device, VkDescriptorSetLayout globalLayout);
    void destroy(VkDevice device);

    // Records outside vkCmdBeginRendering. The lists are readable by later fragment shaders.
    void record(VkCommandBuffer cmd, VkDescriptorSet globalDescriptor) const;

private:
    VkPipeline pipeline_ { VK_NULL_HANDLE };
    VkPipelineLayout pipelineLayout_ { VK_NULL_HANDLE };
};
