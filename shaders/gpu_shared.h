// Definitions shared by C++ (included from shared/vk_types.h) and Slang (included from shaders/*.slang).
// One definition, so field order cannot drift between the two languages. Keep to plain uint/float3 fields.
#pragma once

#ifdef __cplusplus
#include <cstdint>
#include <glm/vec3.hpp>
#define GPU_UINT uint32_t
#define GPU_FLOAT3 glm::vec3
#define GPU_CONSTANT constexpr
#else
#define GPU_UINT uint
#define GPU_FLOAT3 float3
#define GPU_CONSTANT static const
#endif

// Per object id, immutable between scene rebuilds: local bounds plus the draw's index range.
struct GPUCullData {
    GPU_FLOAT3 localCenter;
    GPU_UINT indexCount;
    GPU_FLOAT3 localExtents; // nonnegative local half-sizes
    GPU_UINT firstIndex;
};

// One per opaque object, in draw order (grouped into runs by pipeline + index buffer).
struct GPUCullWorkItem {
    GPU_UINT objectId;
    GPU_UINT runIndex; // opaque run: index of its visible-record counter
    GPU_UINT runStart; // first record of the run in the compacted command buffer
    GPU_UINT padding;
};

// Cull dispatch push constants. The frustum planes come from the scene uniform buffer (SceneData::frustumPlanes).
// Threads [0, opaqueCount) take opaque work items, the next transparentCount take transparent work entries.
struct GPUCullPushConstants {
    GPU_UINT opaqueCount;
    GPU_UINT transparentCount;
    GPU_UINT padding0;
    GPU_UINT padding1;
};
