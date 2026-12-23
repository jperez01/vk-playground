#include "cluster_cull_pass.h"

#include <vk_images.h>
#include <vk_initializers.h>
#include <vk_pipelines.h>

#include "../shaders/gpu_shared.h"

void ClusterCullPass::init(VkDevice device, VkDescriptorSetLayout globalLayout) {
    VkPipelineLayoutCreateInfo layoutInfo = vkinit::pipelineLayoutCreateInfo();
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &globalLayout;
    VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout_));

    pipeline_ = vkutil::createComputePipeline(device, "cluster_cull.comp", pipelineLayout_);
}

void ClusterCullPass::destroy(VkDevice device) {
    vkDestroyPipeline(device, pipeline_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
}

void ClusterCullPass::record(VkCommandBuffer cmd, VkDescriptorSet globalDescriptor) const {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &globalDescriptor, 0, nullptr);
    vkCmdDispatch(cmd, (CLUSTER_COUNT + CLUSTER_WORKGROUP_SIZE - 1) / CLUSTER_WORKGROUP_SIZE, 1, 1);

    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
}
