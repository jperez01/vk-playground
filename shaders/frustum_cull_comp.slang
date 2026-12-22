// GPU two-phase culling: one thread per work item (opaque items first, then transparent ones).
// Early phase (before the depth pyramid): emits the opaque items that were visible last frame and are in the frustum.
// Late phase (after it): tests every item, emits the visible opaque items the early phase did not, writes every
// transparent command, and records visibility for the next frame.
// Layouts come from gpu_shared.h (shared with C++); frustum planes come from the scene uniform buffer.
//
// Opaque items (opaqueWork, persistent, grouped into runs by pipeline + index buffer): a visible object bumps its run's
// counter and copies its command into the run's range of compactedCommands, so the run is drawn with
// vkCmdDrawIndexedIndirectCount.
// Transparent items (transparentWork, rebuilt every frame in back-to-front order): item s always writes
// transparentCommands[s], with instanceCount 1 when visible and 0 otherwise, so draws keep their order.

#include "gpu_shared.h"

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
[[vk::binding(CULL_BINDING_STATS, 0)]] RWStructuredBuffer<uint> cullStats;                              // [0] drawn surfaces, [1] drawn triangles, [2] late opaque, [3] occluded
[[vk::binding(CULL_BINDING_COMPACTED, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> compactedCommands;
[[vk::binding(CULL_BINDING_RUN_COUNTS, 0)]] RWStructuredBuffer<uint> runCounts;                         // visible records written per opaque run
[[vk::binding(CULL_BINDING_SCENE, 0)]] ConstantBuffer<GPUSceneData> sceneData;
[[vk::binding(CULL_BINDING_OPAQUE_WORK, 0)]] StructuredBuffer<GPUCullWorkItem> opaqueWork;
[[vk::binding(CULL_BINDING_TRANSPARENT_WORK, 0)]] StructuredBuffer<uint> transparentWork;               // object ids, far to near
[[vk::binding(CULL_BINDING_TRANSPARENT_CMDS, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> transparentCommands;
[[vk::binding(CULL_BINDING_VISIBILITY, 0)]] RWStructuredBuffer<uint> visibility;                        // per object id, kept across frames
[[vk::binding(CULL_BINDING_DEPTH_PYRAMID, 0)]] Texture2D<float> depthPyramid;                           // reversed Z, farthest depth per texel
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

// Mirrors learning::computeWorldBounds: transform the center and apply |A| to the half-extents.
void computeWorldBounds(float3 localCenter, float3 localHalfExtents, float4x4 worldTransform,
    out float3 worldCenter, out float3 worldHalfExtents)
{
    worldCenter = mul(worldTransform, float4(localCenter, 1.0f)).xyz;
    worldHalfExtents = mul(abs((float3x3)worldTransform), localHalfExtents);
}

// False only when the pyramid proves the world-space box is hidden. Runs in the late phase with mipCount > 0.
bool isBoxUnoccluded(float3 center, float3 halfExtents)
{
    float4 corners[8];
    for (uint i = 0; i < 8; i++) {
        float3 signs = float3(
                (i & 1) != 0 ? 1.0 : -1.0,
                (i & 2) != 0 ? 1.0 : -1.0,
                (i & 4) != 0 ? 1.0 : -1.0);

        corners[i] = mul(sceneData.viewproj, float4(center + signs * halfExtents, 1.0));
        if (corners[i].w <= 0 || corners[i].z > corners[i].w) return true;

        corners[i] /= corners[i].w;
    }

    float4 boundsMin = corners[0];
    float4 boundsMax = corners[0];
    for (uint i = 0; i < 8; i++) {
        boundsMin = min(boundsMin, corners[i]);
        boundsMax = max(boundsMax, corners[i]);
    }

    // Clamp as floats: an off-screen corner gives a negative pixel, which a uint cannot hold.
    float2 lastPixel = float2(params.viewportExtent - 1);
    uint2 pixelMin = uint2(clamp((boundsMin.xy * 0.5 + 0.5) * float2(params.viewportExtent), 0.0, lastPixel));
    uint2 pixelMax = uint2(clamp((boundsMax.xy * 0.5 + 0.5) * float2(params.viewportExtent), 0.0, lastPixel));
    uint2 rectSize = pixelMax - pixelMin;
    uint size = max(max(rectSize.x, rectSize.y), 1u);

    uint mip = uint(clamp(ceil(log2(float(size))) - 1, 0, params.mipCount - 1));

    uint2 texel1 = pixelMin >> (mip + 1);
    uint2 texel2 = pixelMax >> (mip + 1);

    // The rectangle spans at most two texels per axis at this mip; a smaller span repeats reads, which min ignores.
    float farthest = min(
        min(depthPyramid.Load(int3(texel1.x, texel1.y, mip)), depthPyramid.Load(int3(texel2.x, texel1.y, mip))),
        min(depthPyramid.Load(int3(texel1.x, texel2.y, mip)), depthPyramid.Load(int3(texel2.x, texel2.y, mip))));
    if (boundsMax.z < farthest) return false;

    return true;
}

void countDrawn(uint indexCount)
{
    uint previous;
    InterlockedAdd(cullStats[0], 1u, previous);
    InterlockedAdd(cullStats[1], indexCount / 3u, previous);
}

// Workgroup size CULL_WORKGROUP_SIZE (gpu_shared.h). The early phase dispatches over opaqueCount items, the late phase
// over opaqueCount + transparentCount.
[shader("compute")]
[numthreads(CULL_WORKGROUP_SIZE, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
    uint t = threadId.x;
    bool late = params.phase == CULL_PHASE_LATE;
    // The last group is usually partial; extra threads must not touch memory.
    if (t >= params.opaqueCount + (late ? params.transparentCount : 0u)) { return; }

    bool opaque = t < params.opaqueCount;
    uint id;
    if (opaque) {
        id = opaqueWork[t].objectId;
    } else {
        id = transparentWork[t - params.opaqueCount];
    }

    bool wasVisible = visibility[id] != 0;
    if (!late && !wasVisible) { return; }

    GPUCullData data = cullData[id];
    float3 worldCenter;
    float3 worldHalfExtents;
    computeWorldBounds(data.localCenter, data.localExtents, objects[id].worldMatrix, worldCenter, worldHalfExtents);
    bool visible = isBoxPotentiallyVisible(worldCenter, worldHalfExtents);
    if (late && visible && params.mipCount > 0) {
        visible = isBoxUnoccluded(worldCenter, worldHalfExtents);
        if (!visible) {
            InterlockedAdd(cullStats[3], 1);
        }
    }

    DrawIndexedIndirectCommand command;
    command.indexCount = data.indexCount;
    command.instanceCount = visible ? 1u : 0u;
    command.firstIndex = data.firstIndex;
    command.vertexOffset = 0;
    command.firstInstance = id;

    if (opaque) {
        if (late) { visibility[id] = visible ? 1u : 0u; }
        // The early phase drew every visible item that was also visible last frame.
        if (visible && !(late && wasVisible)) {
            GPUCullWorkItem item = opaqueWork[t];
            uint commandBase = late ? params.opaqueCount : 0u;
            uint countBase = late ? params.runCount : 0u;
            uint outputIndex;
            // Run capacity equals run length, so the output index never leaves the run's range.
            InterlockedAdd(runCounts[countBase + item.runIndex], 1u, outputIndex);
            compactedCommands[commandBase + item.runStart + outputIndex] = command;
            countDrawn(data.indexCount);
            if (late) {
                uint previous;
                InterlockedAdd(cullStats[2], 1u, previous);
            }
        }
    } else {
        // Every transparent slot is written every frame, so a hidden surface never keeps a stale instanceCount = 1.
        transparentCommands[t - params.opaqueCount] = command;
        if (visible) { countDrawn(data.indexCount); }
    }
}
