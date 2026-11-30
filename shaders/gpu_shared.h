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

// runIndex of slots that are not compacted: transparent surfaces keep their slot and get instanceCount 0/1.
GPU_CONSTANT GPU_UINT GPU_CULL_IN_PLACE = 0xFFFFFFFFu;

// One per draw-surface slot; slot i describes the same surface as indirect record i.
struct GPUCullObject {
    GPU_FLOAT3 center;      // world-space box center
    GPU_UINT runIndex;      // compacted run (index into the run counters) or GPU_CULL_IN_PLACE
    GPU_FLOAT3 halfExtents; // nonnegative world-space half-sizes
    GPU_UINT runStart;      // first record of the slot's run in the compacted command buffer
};

// Cull dispatch push constants. The frustum planes come from the scene uniform buffer (SceneData::frustumPlanes).
struct GPUCullPushConstants {
    GPU_UINT objectCount; // valid slots this dispatch
    GPU_UINT padding0;
    GPU_UINT padding1;
    GPU_UINT padding2;
};
