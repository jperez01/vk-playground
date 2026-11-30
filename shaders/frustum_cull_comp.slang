// GPU frustum culling: one thread per draw-surface slot.
// Layouts mirror GPUCullObject / GPUCullPushConstants in shared/vk_types.h; change both together.

// Slots with runIndex == IN_PLACE (transparent surfaces) keep their slot and get instanceCount 0/1 in drawCommands.
// All other slots belong to a compacted run: a visible slot copies its record to compactedCommands and bumps the
// run's counter, so the run is drawn with vkCmdDrawIndexedIndirectCount.
static const uint IN_PLACE = 0xFFFFFFFFu;

struct CullObject {
    float3 center;      // world-space box center
    uint runIndex;      // compacted run (index into runCounts) or IN_PLACE
    float3 halfExtents; // nonnegative world-space half-sizes
    uint runStart;      // first record of this slot's run in compactedCommands
};

struct CullParams {
    float4 planes[6];   // xyz: inward normal, w: offset (unnormalized, same order as the CPU planes)
    uint objectCount;   // valid slots this dispatch
    uint padding0;
    uint padding1;
    uint padding2;
};

// Same five 32-bit fields as VkDrawIndexedIndirectCommand (stride 20 bytes).
struct DrawIndexedIndirectCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

[[vk::binding(0, 0)]] StructuredBuffer<CullObject> cullObjects;
[[vk::binding(1, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> drawCommands;
[[vk::binding(2, 0)]] RWStructuredBuffer<uint> cullStats; // [0] visible surfaces, [1] visible triangles
[[vk::binding(3, 0)]] RWStructuredBuffer<DrawIndexedIndirectCommand> compactedCommands;
[[vk::binding(4, 0)]] RWStructuredBuffer<uint> runCounts; // visible records written per compacted run
[[vk::push_constant]] ConstantBuffer<CullParams> params;

// Mirrors learning::isBoxPotentiallyVisible: reject only when one plane excludes the whole box.
bool isBoxPotentiallyVisible(float3 center, float3 halfExtents)
{
    for (int i = 0; i < params.planes.getCount(); i++) {
        var plane = params.planes[i];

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

    CullObject object = cullObjects[slot];
    bool visible = isBoxPotentiallyVisible(object.center, object.halfExtents);
    if (!visible) {
        // Every in-place slot is written every dispatch, so a hidden surface never keeps a stale instanceCount = 1.
        if (object.runIndex == IN_PLACE) { drawCommands[slot].instanceCount = 0u; }
        return;
    }
    DrawIndexedIndirectCommand command = drawCommands[slot];
    if (object.runIndex == IN_PLACE) {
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
