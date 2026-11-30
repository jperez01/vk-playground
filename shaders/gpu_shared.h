// Definitions shared by C++ (included from shared/vk_types.h) and Slang (included from shaders/*.slang).
// One definition, so field order cannot drift between the two languages. Keep to uint, float3, float4x4 and 64-bit
// address fields; the GPU_* macros map each to its language's type.
#pragma once

#ifdef __cplusplus
#include <cstdint>
#include <glm/vec3.hpp>
#include <glm/mat4x4.hpp>
#define GPU_UINT uint32_t
#define GPU_FLOAT3 glm::vec3
#define GPU_FLOAT4X4 glm::mat4
#define GPU_ADDRESS uint64_t
#else
#define GPU_UINT uint
#define GPU_FLOAT3 float3
#define GPU_FLOAT4X4 float4x4
#define GPU_ADDRESS uint64_t
#endif

// Cull compute descriptor set (set 0 of the cull pipeline).
#define CULL_BINDING_CULL_DATA        0
#define CULL_BINDING_OBJECTS          1
#define CULL_BINDING_STATS            2
#define CULL_BINDING_COMPACTED        3
#define CULL_BINDING_RUN_COUNTS       4
#define CULL_BINDING_SCENE            5
#define CULL_BINDING_OPAQUE_WORK      6
#define CULL_BINDING_TRANSPARENT_WORK 7
#define CULL_BINDING_TRANSPARENT_CMDS 8
// Global (mesh) descriptor set: binding of the per-object storage buffer.
#define GLOBAL_BINDING_OBJECTS        2
#define CULL_WORKGROUP_SIZE           64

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

// Per-object data read by the mesh and cull shaders, indexed by object id (= draw firstInstance).
struct GPUObjectData {
    GPU_FLOAT4X4 worldMatrix;
    GPU_FLOAT4X4 normalMatrix;  // transpose(inverse(worldMatrix))
    GPU_ADDRESS vertexBuffer;   // device address of the mesh's Vertex array
    GPU_ADDRESS materialBuffer; // device address of its GLTFMaterialData
};
