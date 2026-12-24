// SurfaceBinder: redundant-state filter for mesh draws. Binds pipeline, cull mode, global descriptor set and index
// buffer only when they change; the caller issues the draw. Viewport and scissor are set once per pass by the caller.

#pragma once

#include <vk_types.h>

struct SurfaceBinder {
    VkCommandBuffer cmd;
    VkDescriptorSet globalDescriptor;
    VkPipeline overridePipeline = VK_NULL_HANDLE;  // when set, drawn with instead of each material's own pipeline
    MaterialPipeline* lastPipeline = nullptr;
    VkBuffer lastIndexBuffer = VK_NULL_HANDLE;

    void bind(MaterialPipeline* pipeline, VkBuffer indexBuffer) {
        if (pipeline != lastPipeline) {
            lastPipeline = pipeline;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              overridePipeline ? overridePipeline : pipeline->pipeline);
            vkCmdSetCullMode(cmd, pipeline->cullMode);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->layout, 0, 1, &globalDescriptor, 0,
                                    nullptr);
        }
        if (indexBuffer != lastIndexBuffer) {
            lastIndexBuffer = indexBuffer;
            vkCmdBindIndexBuffer(cmd, indexBuffer, 0, VK_INDEX_TYPE_UINT32);
        }
    }

    // The editor guide pipeline replaces the mesh bindings; force a rebind afterwards.
    void invalidatePipeline() { lastPipeline = nullptr; }
};
