#include "gpu_shared.h"

[[vk::binding(0, 0)]] ConstantBuffer<GPUSceneData> sceneData;
[[vk::binding(GLOBAL_BINDING_LIGHTS, 0)]] StructuredBuffer<GPULight> sceneLights;
[[vk::binding(GLOBAL_BINDING_CLUSTERS, 0)]] RWStructuredBuffer<GPUCluster> clusters;

// Whether a light's reach (a sphere) touches a cluster's box. Everything is in view space.
bool lightTouchesBox(float3 center, float radius, float3 boxMin, float3 boxMax) {
    float3 closestPoint = clamp(center, boxMin, boxMax);
    if (distance(closestPoint, center) > radius) return false;

    return true;
}

// View-space bounds of a cluster; the grid matches clusterIndex() in basic.slang. The camera looks along -z.
void clusterBox(uint3 cell, out float3 boxMin, out float3 boxMax) {
    float near = sceneData.clusterParams.z;
    float far = sceneData.clusterParams.w;
    float nearDepth = near * pow(far / near, float(cell.z) / CLUSTER_COUNT_Z);
    float farDepth = near * pow(far / near, float(cell.z + 1) / CLUSTER_COUNT_Z);

    float2 grid = float2(CLUSTER_COUNT_X, CLUSTER_COUNT_Y);
    float2 projScale = float2(sceneData.proj[0][0], sceneData.proj[1][1]);
    // View-space x/y per unit of depth at the two opposite tile corners.
    float2 a = (float2(cell.xy) / grid * 2.0f - 1.0f) / projScale;
    float2 b = (float2(cell.xy + 1) / grid * 2.0f - 1.0f) / projScale;
    float2 low = min(a, b);
    float2 high = max(a, b);

    boxMin = float3(min(low * nearDepth, low * farDepth), -farDepth);
    boxMax = float3(max(high * nearDepth, high * farDepth), -nearDepth);
}

[shader("compute")]
[numthreads(CLUSTER_WORKGROUP_SIZE, 1, 1)]
void main(uint3 threadId : SV_DispatchThreadID) {
    uint index = threadId.x;
    if (index >= CLUSTER_COUNT) return;

    uint3 cell = uint3(
        index % CLUSTER_COUNT_X,
        index / CLUSTER_COUNT_X % CLUSTER_COUNT_Y,
        index / (CLUSTER_COUNT_X * CLUSTER_COUNT_Y));
    float3 boxMin, boxMax;
    clusterBox(cell, boxMin, boxMax);

    // count keeps growing past the list's capacity, so readers can tell that lights were dropped.
    uint count = 0;
    // Directional lights go first so that a full list never drops them.
    for (uint i = 0; i < sceneData.lightCount; i++) {
        if (sceneLights[i].type != LIGHT_TYPE_DIRECTIONAL) continue;
        if (count < MAX_LIGHTS_PER_CLUSTER) clusters[index].lightIndices[count] = i;
        count++;
    }
    for (uint i = 0; i < sceneData.lightCount; i++) {
        GPULight light = sceneLights[i];
        if (light.type == LIGHT_TYPE_DIRECTIONAL) continue;
        float3 center = mul(sceneData.view, float4(light.position, 1.0f)).xyz;
        if (!lightTouchesBox(center, light.range, boxMin, boxMax)) continue;
        if (count < MAX_LIGHTS_PER_CLUSTER) clusters[index].lightIndices[count] = i;
        count++;
    }
    clusters[index].count = count;
}
