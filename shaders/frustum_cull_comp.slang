// GPU frustum culling: one thread per draw-surface slot.
// Layouts come from gpu_shared.h (shared with C++); the frustum planes come from the scene uniform buffer (scene_data.slang).

#include "gpu_shared.h"
#include "scene_data.slang"

// Slots with runIndex == GPU_CULL_IN_PLACE (transparent surfaces) keep their slot and get instanceCount 0/1 in drawCommands.
// All other slots belong to a compacted run: a visible slot copies its record to compactedCommands and bumps the
// run's counter, so the run is drawn with vkCmdDrawIndexedIndirectCount.

// Same five 32-bit fields as VkDrawIndexedIndirectCommand (stride 20 bytes).
struct DrawIndexedIndirectCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

[[vk::binding(0, 0)]] StructuredBuffer<GPUCullObject> cullObjects;
[[vk::binding(1, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> drawCommands;
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> cullStats; // [0] visible surfaces, [1] visible triangles
[[vk::binding(3, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> compactedCommands;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> runCounts; // visible records written per compacted run
[[vk::push_constant]] ConstantBuffer<GPUCullPushConstants> params;
[[vk::binding(5, 0)]] ConstantBuffer<SceneData> sceneData;

// Mirrors learning::isBoxPotentiallyVisible: reject only when one plane excludes the whole box.
bool isBoxPotentiallyVisible(float3 center, float3 halfExtents)
{
    for (int i = 0; i < 6; i++) {
        var plane = sceneData.frustumPlanes[i];

        var centerValue = dot(plane.xyz, center) + plane.w;
        var radius = dot(abs(plane.xyz), halfExtents);

        var largestValue = centerValue + radius;
        if (largestValue < 0) return false;
    }
    return true;
}

// Workgroup size 64: dispatch ceil(objectCount / 64) groups.
[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
    uint slot = threadId.x;
    // The last group is usually partial; extra threads must not touch memory.
    if (slot >= params.objectCount) { return; }

    GPUCullObject object = cullObjects[slot];
    bool visible = isBoxPotentiallyVisible(object.center, object.halfExtents);
    if (!visible) {
        // Every in-place slot is written every dispatch, so a hidden surface never keeps a stale instanceCount = 1.
        if (object.runIndex == GPU_CULL_IN_PLACE) { drawCommands[slot].instanceCount = 0u; }
        return;
    }
    DrawIndexedIndirectCommand command = drawCommands[slot];
    if (object.runIndex == GPU_CULL_IN_PLACE) {
        drawCommands[slot].instanceCount = 1u;
    } else {
        // Run capacity equals run length, so the output index never leaves the run's range.
        uint outputIndex;
        InterlockedAdd(runCounts[object.runIndex], 1u, outputIndex);
        command.instanceCount = 1u;
        compactedCommands[object.runStart + outputIndex] = command;
    }
    uint previous;
    InterlockedAdd(cullStats[0], 1u, previous);
    InterlockedAdd(cullStats[1], command.indexCount / 3u, previous);
}
