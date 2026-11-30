// GPU frustum culling: one thread per work item (opaque items first, then transparent ones).
// Layouts come from gpu_shared.h (shared with C++); the frustum planes come from the scene uniform buffer (scene_data.slang).
//
// Opaque items (opaqueWork, persistent, grouped into runs by pipeline + index buffer): a visible object bumps its run's
// counter and copies its command into the run's range of compactedCommands, so the run is drawn with
// vkCmdDrawIndexedIndirectCount.
// Transparent items (transparentWork, rebuilt every frame in back-to-front order): item s always writes
// transparentCommands[s], with instanceCount 1 when visible and 0 otherwise, so draws keep their order.

#include "gpu_shared.h"
#include "scene_data.slang"

// Same five 32-bit fields as VkDrawIndexedIndirectCommand (stride 20 bytes).
struct DrawIndexedIndirectCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

// Cull descriptor set; binding numbers are CULL_BINDING_* in gpu_shared.h, written by writeCullDescriptor in vk_engine.cpp.
[[vk::binding(CULL_BINDING_CULL_DATA, 0)]] StructuredBuffer<GPUCullData> cullData;                       // per object id
[[vk::binding(CULL_BINDING_OBJECTS, 0)]] StructuredBuffer<GPUObjectData> objects;                        // persistent object buffer, per object id
[[vk::binding(CULL_BINDING_STATS, 0)]] RWStructuredBuffer<uint> cullStats;                              // [0] visible surfaces, [1] visible triangles
[[vk::binding(CULL_BINDING_COMPACTED, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> compactedCommands;
[[vk::binding(CULL_BINDING_RUN_COUNTS, 0)]] RWStructuredBuffer<uint> runCounts;                         // visible records written per opaque run
[[vk::binding(CULL_BINDING_SCENE, 0)]] ConstantBuffer<SceneData> sceneData;
[[vk::binding(CULL_BINDING_OPAQUE_WORK, 0)]] StructuredBuffer<GPUCullWorkItem> opaqueWork;
[[vk::binding(CULL_BINDING_TRANSPARENT_WORK, 0)]] StructuredBuffer<uint> transparentWork;               // object ids, far to near
[[vk::binding(CULL_BINDING_TRANSPARENT_CMDS, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> transparentCommands;
[[vk::push_constant]] ConstantBuffer<GPUCullPushConstants> params;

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

// Mirrors learning::computeWorldBounds: world-axis-aligned enclosure of the eight transformed corners.
void computeWorldBounds(float3 localCenter, float3 localHalfExtents, float4x4 worldTransform,
    out float3 worldCenter, out float3 worldHalfExtents)
{
    float4 smallestCoords = float4(0);
    float4 largestCoords = float4(0);
    bool first = true;
    for (int i = -1; i <= 1; i += 2) {
        for (int j = -1; j <= 1; j += 2) {
            for (int k = -1; k <= 1; k += 2) {
                float3 corner = localCenter + float3(i, j, k) * localHalfExtents;
                float4 transformedCorner = mul(worldTransform, float4(corner, 1.0f));
                if (first) {
                    smallestCoords = transformedCorner;
                    largestCoords = transformedCorner;
                    first = false;
                } else {
                    largestCoords = max(transformedCorner, largestCoords);
                    smallestCoords = min(transformedCorner, smallestCoords);
                }
            }
        }
    }
    worldCenter = ((smallestCoords + largestCoords) / 2.0f).xyz;
    worldHalfExtents = ((largestCoords - smallestCoords) / 2.0f).xyz;
}

// Workgroup size CULL_WORKGROUP_SIZE (gpu_shared.h): dispatch ceil((opaqueCount + transparentCount) / CULL_WORKGROUP_SIZE) groups.
[shader("compute")]
[numthreads(CULL_WORKGROUP_SIZE, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
    uint t = threadId.x;
    // The last group is usually partial; extra threads must not touch memory.
    if (t >= params.opaqueCount + params.transparentCount) { return; }

    bool opaque = t < params.opaqueCount;
    uint id;
    if (opaque) {
        id = opaqueWork[t].objectId;
    } else {
        id = transparentWork[t - params.opaqueCount];
    }

    GPUCullData data = cullData[id];
    float3 worldCenter;
    float3 worldHalfExtents;
    computeWorldBounds(data.localCenter, data.localExtents, objects[id].worldMatrix, worldCenter, worldHalfExtents);
    bool visible = isBoxPotentiallyVisible(worldCenter, worldHalfExtents);

    DrawIndexedIndirectCommand command;
    command.indexCount = data.indexCount;
    command.instanceCount = visible ? 1u : 0u;
    command.firstIndex = data.firstIndex;
    command.vertexOffset = 0;
    command.firstInstance = id;

    if (opaque) {
        // Run capacity equals run length, so the output index never leaves the run's range.
        if (visible) {
            GPUCullWorkItem item = opaqueWork[t];
            uint outputIndex;
            InterlockedAdd(runCounts[item.runIndex], 1u, outputIndex);
            compactedCommands[item.runStart + outputIndex] = command;
        }
    } else {
        // Every transparent slot is written every dispatch, so a hidden surface never keeps a stale instanceCount = 1.
        transparentCommands[t - params.opaqueCount] = command;
    }
    if (visible) {
        uint previous;
        InterlockedAdd(cullStats[0], 1u, previous);
        InterlockedAdd(cullStats[1], data.indexCount / 3u, previous);
    }
}
