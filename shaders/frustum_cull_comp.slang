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

// Exact 144-byte layout of GPUObjectData (the persistent object buffer); only the matrices are read here.
struct ObjectData {
    float4x4 modelMatrix;
    float4x4 normalMatrix;
    uint64_t vertexBuffer;
    uint64_t material;
};

// Cull descriptor set; keep in sync with initDescriptors / rebuildGpuScene in vk_engine.cpp.
[[vk::binding(0, 0)]] StructuredBuffer<GPUCullData> cullData;                     // per object id
[[vk::binding(1, 0)]] StructuredBuffer<ObjectData> objects;                       // persistent object buffer, per object id
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> cullStats;                         // [0] visible surfaces, [1] visible triangles
[[vk::binding(3, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> compactedCommands;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> runCounts;                         // visible records written per opaque run
[[vk::binding(5, 0)]] ConstantBuffer<SceneData> sceneData;
[[vk::binding(6, 0)]] StructuredBuffer<GPUCullWorkItem> opaqueWork;
[[vk::binding(7, 0)]] StructuredBuffer<uint> transparentWork;                     // object ids, far to near
[[vk::binding(8, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> transparentCommands;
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

// Workgroup size 64: dispatch ceil((opaqueCount + transparentCount) / 64) groups.
[shader("compute")]
[numthreads(64, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
    uint t = threadId.x;
    // The last group is usually partial; extra threads must not touch memory.
    if (t >= params.opaqueCount + params.transparentCount) { return; }

    bool opaque = t < params.opaqueCount;
    GPUCullWorkItem item = { 0u, 0u, 0u, 0u };
    uint transparentSlot = 0u;
    uint id;
    if (opaque) {
        item = opaqueWork[t];
        id = item.objectId;
    } else {
        transparentSlot = t - params.opaqueCount;
        id = transparentWork[transparentSlot];
    }

    GPUCullData data = cullData[id];
    float3 worldCenter;
    float3 worldHalfExtents;
    computeWorldBounds(data.localCenter, data.localExtents, objects[id].modelMatrix, worldCenter, worldHalfExtents);
    bool visible = isBoxPotentiallyVisible(worldCenter, worldHalfExtents);

    DrawIndexedIndirectCommand command;
    command.indexCount = data.indexCount;
    command.instanceCount = visible ? 1u : 0u;
    command.firstIndex = data.firstIndex;
    command.vertexOffset = 0;
    command.firstInstance = id;

    if (!opaque) {
        // Every transparent slot is written every dispatch, so a hidden surface never keeps a stale instanceCount = 1.
        transparentCommands[transparentSlot] = command;
    } else if (visible) {
        // Run capacity equals run length, so the output index never leaves the run's range.
        uint outputIndex;
        InterlockedAdd(runCounts[item.runIndex], 1u, outputIndex);
        compactedCommands[item.runStart + outputIndex] = command;
    }
    if (!visible) { return; }
    uint previous;
    InterlockedAdd(cullStats[0], 1u, previous);
    InterlockedAdd(cullStats[1], data.indexCount / 3u, previous);
}
