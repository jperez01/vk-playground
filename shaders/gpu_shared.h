// CPU/GPU memory layouts shared by C++ and Slang. GPU_* macros map types and
// let the host supply defaults without changing the shader declaration.
#pragma once

#ifdef __cplusplus
#include <cstddef>
#include <cstdint>
#include <glm/mat4x4.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#define GPU_INT std::int32_t
#define GPU_INT3 glm::ivec3
#define GPU_UINT std::uint32_t
#define GPU_UINT2 glm::uvec2
#define GPU_FLOAT3 glm::vec3
#define GPU_FLOAT4 glm::vec4
#define GPU_FLOAT4X4 glm::mat4
#define GPU_BUFFER_PTR(T) std::uint64_t
#define GPU_HOST_DEFAULT(...) = {__VA_ARGS__}
#else
#define GPU_INT int
#define GPU_INT3 int3
#define GPU_UINT uint
#define GPU_UINT2 uint2
#define GPU_FLOAT3 float3
#define GPU_FLOAT4 float4
#define GPU_FLOAT4X4 float4x4
#define GPU_BUFFER_PTR(T) T*
#define GPU_HOST_DEFAULT(...)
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
#define CULL_BINDING_VISIBILITY       9
#define CULL_BINDING_DEPTH_PYRAMID    10
// GPUCullPushConstants::phase
#define CULL_PHASE_EARLY              0
#define CULL_PHASE_LATE               1
// Global (mesh) descriptor set: binding of the per-object storage buffer.
#define GLOBAL_BINDING_OBJECTS        2
#define GLOBAL_BINDING_LIGHTS         3
#define MAX_SCENE_LIGHTS              256
#define CLUSTER_COUNT_X               16
#define CLUSTER_COUNT_Y               9
#define CLUSTER_COUNT_Z               24
#define CLUSTER_COUNT                 (CLUSTER_COUNT_X * CLUSTER_COUNT_Y * CLUSTER_COUNT_Z)
#define CLUSTER_WORKGROUP_SIZE        64
#define MAX_LIGHTS_PER_CLUSTER        64
#define GLOBAL_BINDING_CLUSTERS       4
// GPUSceneData::viewMode
#define VIEW_MODE_LIT                 0
#define VIEW_MODE_LIGHTING_ONLY       1
#define VIEW_MODE_BASE_COLOR          2
#define VIEW_MODE_NORMAL              3
#define VIEW_MODE_ROUGHNESS           4
#define VIEW_MODE_METALNESS           5
#define VIEW_MODE_OCCLUSION           6
#define VIEW_MODE_EMISSIVE            7
#define VIEW_MODE_VERTEX_NORMAL       8
#define VIEW_MODE_UV                  9
#define VIEW_MODE_TEXTURE_DENSITY     10
#define VIEW_MODE_DEPTH               11
#define VIEW_MODE_WIREFRAME           12
#define VIEW_MODE_SHADOW_CASCADES     13
#define VIEW_MODE_CLUSTER_TILES       14
#define VIEW_MODE_CLUSTER_SLICES      15
#define VIEW_MODE_CLUSTER_LIGHTS      16
#define LIGHT_TYPE_DIRECTIONAL        0
#define LIGHT_TYPE_POINT              1
#define LIGHT_TYPE_SPOT               2
#define CULL_WORKGROUP_SIZE           64

// GPUGLTFMaterial::flags
// Textured PBR: metalRoughTexID is an occlusion(R)/roughness(G)/metalness(B) map, normalTexID a two-channel (RG)
// tangent-space map with +green pointing down the image (DirectX convention). The metallic/roughness/ao texture
// IDs, when set, override the matching channel of the ORM map.
#define MATERIAL_FLAG_PBR_TEXTURES    1
// Maps follow glTF instead: +green points up in normal maps, and the ORM map's red channel is not occlusion.
#define MATERIAL_FLAG_GLTF_MAPS       2
#define MATERIAL_FLAG_ALPHA_BLEND     4
#define MATERIAL_FLAG_TWO_SIDED       8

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

// Cull dispatch push constants. Frustum planes come from GPUSceneData.
// Threads [0, opaqueCount) take opaque work items, the next transparentCount take transparent work entries.
// The late phase writes its opaque records at opaqueCount onwards and its run counts at runCount onwards.
struct GPUCullPushConstants {
    GPU_UINT opaqueCount;
    GPU_UINT transparentCount;
    GPU_UINT phase;           // CULL_PHASE_*
    GPU_UINT runCount;        // opaque runs
    GPU_UINT2 viewportExtent; // valid geometry depth region the pyramid was built from
    GPU_UINT mipCount;        // 0: no pyramid, skip the occlusion test
    GPU_UINT padding0;
};

// Counters the cull shader accumulates with atomics, one set per frame slot. The CPU reads them back after that slot's
// timeline wait, so stats lag the current frame.
struct GPUCullStats {
    GPU_UINT visibleSurfaces;  // drawn by either phase
    GPU_UINT visibleTriangles;
    GPU_UINT lateSurfaces;     // opaque surfaces only the late phase drew
    GPU_UINT occludedSurfaces; // in the frustum, hidden by the depth pyramid
};

#define TONEMAP_ACES                  0
#define TONEMAP_KHRONOS_NEUTRAL       1
#define TONEMAP_REINHARD              2
#define TONEMAP_NONE                  3 // clamp only

// Tonemap pass push constants: bloom is added to the HDR color, which is then multiplied by `exposure`.
struct GPUTonemapPushConstants {
    float exposure;
    GPU_UINT tonemapOperator; // TONEMAP_*
    float bloomIntensity;     // 0: bloom is not sampled
    GPU_UINT padding0;
    float bloomUvPerTexelX;   // bloom uv per draw-image texel (maps the draw extent onto the valid bloom region)
    float bloomUvPerTexelY;
    GPU_UINT padding1;
    GPU_UINT padding2;
};

#define BLOOM_MODE_PREFILTER          0
#define BLOOM_MODE_DOWN               1
#define BLOOM_MODE_UP                 2

// Bloom pass push constants. One dispatch fills a mip of the bloom image from the previous one (or the draw image).
struct GPUBloomPushConstants {
    float srcScaleX;          // source uv scale: valid source region / allocated source size
    float srcScaleY;
    GPU_UINT dstWidth;        // valid destination region
    GPU_UINT dstHeight;
    float threshold;          // PREFILTER: brightness below this contributes nothing
    GPU_UINT mode;            // BLOOM_MODE_*
    GPU_UINT padding0;
    GPU_UINT padding1;
};

// Depth pyramid push constants. Pass 1 (baseMip 0) reads the geometry depth; pass 2 (baseMip 6) reads mip 5 of the
// pyramid. Both passes receive the extents of pass 1.
struct GPUDepthPyramidPushConstants {
    GPU_UINT2 viewportExtent; // valid geometry depth region
    GPU_UINT2 paddedExtent;   // viewport rounded up to a power of two per axis
    GPU_UINT mipCount;        // total mips in the pyramid
    GPU_UINT baseMip;         // first mip this pass writes
};

#define SHADOW_CASCADE_COUNT          3
#define SHADOW_MAP_SIZE               2048

// Shadow depth pass push constants (vertex stage).
struct GPUShadowPushConstants {
    GPU_FLOAT4X4 lightViewProj;
};

struct Vertex {
    GPU_FLOAT3 position;
    float uv_x;
    GPU_FLOAT3 normal;
    float uv_y;
    GPU_FLOAT4 color;
};

struct GPUGLTFMaterial {
    GPU_FLOAT4 colorFactors;
    GPU_FLOAT4 metal_rough_factors; // x: metallic, y: roughness, z: normal map scale, w: occlusion strength
    GPU_INT colorTexID;
    GPU_INT metalRoughTexID;
    GPU_INT normalTexID; // -1: no normal map
    GPU_INT flags;       // MATERIAL_FLAG_*
    GPU_FLOAT4 emissiveFactors; // xyz: linear emitted radiance scale (multiplies the emissive map); w: alpha cutoff
    GPU_INT emissiveTexID;  // -1: none; sRGB color map
    GPU_INT metallicTexID;  // -1: none; single-channel (R) overrides the ORM map's metalness
    GPU_INT roughnessTexID; // -1: none; single-channel (R) overrides the ORM map's roughness
    GPU_INT aoTexID;        // -1: none; single-channel (R) overrides the ORM map's occlusion
};

// Per-object data read by the mesh and cull shaders, indexed by object id (= draw firstInstance).
struct GPUObjectData {
    GPU_FLOAT4X4 worldMatrix;
    GPU_FLOAT4X4 normalMatrix;  // transpose(inverse(worldMatrix))
    // Slang loads typed device pointers directly, without SPIR-V's Int64 capability.
    GPU_BUFFER_PTR(Vertex) vertexBuffer;
    GPU_BUFFER_PTR(GPUGLTFMaterial) materialBuffer;
};

// One enabled scene light in world units; color already includes intensity, global scale and the meter conversion.
struct GPULight {
    GPU_FLOAT3 position;
    float range;            // world units
    GPU_FLOAT3 direction;   // normalized, direction the light travels
    GPU_UINT type;          // LIGHT_TYPE_*
    GPU_FLOAT3 color;
    float spotScale;        // spot cone: saturate(dot(-L, direction) * spotScale + spotOffset)
    float spotOffset;
    GPU_UINT padding0;
    GPU_UINT padding1;
    GPU_UINT padding2;
};

struct GPUCluster {
    GPU_UINT count; // lights that touch the cluster; entries past MAX_LIGHTS_PER_CLUSTER are not stored
    GPU_UINT lightIndices[MAX_LIGHTS_PER_CLUSTER];
};

struct GPUSceneData {
    GPU_FLOAT4X4 view;
    GPU_FLOAT4X4 proj;
    GPU_FLOAT4X4 viewproj;
    GPU_FLOAT4 ambientColor;
    GPU_FLOAT4 sunlightDirection GPU_HOST_DEFAULT(1.0f, -0.5f, -1.0f, 0.0f); // w: sun power
    GPU_FLOAT4 sunlightColor GPU_HOST_DEFAULT(1.0f, 1.0f, 1.0f, 0.0f);
    GPU_FLOAT4 frustumPlanes[6]; // xyz: inward normal, w: offset; extractFrustumPlanes order
    GPU_UINT lightCount;
    GPU_INT shadowLightIndex; // index in the light array of the light the shadow maps belong to; -1: the editor sun
    GPU_INT viewMode; // VIEW_MODE_*
    GPU_INT clusterShading GPU_HOST_DEFAULT(1); // 0: shade with every light
    // Cascaded sun shadow maps; see learning::computeShadowCascades.
    GPU_FLOAT4X4 cascadeViewProj[SHADOW_CASCADE_COUNT]; // world -> clip; reverse depth (closer to the light = larger)
    GPU_FLOAT4 cascadeSplits;     // xyz: far view-space distance of each cascade
    GPU_FLOAT4 cascadeTexelSize;  // xyz: world units per shadow texel
    GPU_FLOAT4 cascadeDepthBias;  // xyz: constant depth bias (shadow depth units)
    GPU_INT3 shadowTexIDs;        // global texture slots of the cascade depth maps (nearest sampler)
    GPU_INT shadowEnabled;        // 0: no sun shadows this frame
    float shadowNormalBiasTexels; // receiver offset along its normal, in shadow texels
    GPU_UINT padding2;
    GPU_UINT padding3;
    GPU_UINT padding4;
    GPU_FLOAT4 clusterParams; // x: viewport width, y: viewport height (pixels), z: near, w: far (view distance)
};

#undef GPU_INT
#undef GPU_INT3
#undef GPU_UINT
#undef GPU_UINT2
#undef GPU_FLOAT3
#undef GPU_FLOAT4
#undef GPU_FLOAT4X4
#undef GPU_BUFFER_PTR
#undef GPU_HOST_DEFAULT

#ifdef __cplusplus
static_assert(sizeof(GPUObjectData) == 144);
static_assert(offsetof(GPUObjectData, worldMatrix) == 0);
static_assert(offsetof(GPUObjectData, normalMatrix) == 64);
static_assert(offsetof(GPUObjectData, vertexBuffer) == 128);
static_assert(offsetof(GPUObjectData, materialBuffer) == 136);

static_assert(sizeof(Vertex) == 48);
static_assert(offsetof(Vertex, position) == 0);
static_assert(offsetof(Vertex, uv_x) == 12);
static_assert(offsetof(Vertex, normal) == 16);
static_assert(offsetof(Vertex, uv_y) == 28);
static_assert(offsetof(Vertex, color) == 32);

static_assert(sizeof(GPUGLTFMaterial) == 80);
static_assert(offsetof(GPUGLTFMaterial, colorFactors) == 0);
static_assert(offsetof(GPUGLTFMaterial, metal_rough_factors) == 16);
static_assert(offsetof(GPUGLTFMaterial, colorTexID) == 32);
static_assert(offsetof(GPUGLTFMaterial, metalRoughTexID) == 36);
static_assert(offsetof(GPUGLTFMaterial, normalTexID) == 40);
static_assert(offsetof(GPUGLTFMaterial, flags) == 44);
static_assert(offsetof(GPUGLTFMaterial, emissiveFactors) == 48);
static_assert(offsetof(GPUGLTFMaterial, emissiveTexID) == 64);
static_assert(offsetof(GPUGLTFMaterial, metallicTexID) == 68);
static_assert(offsetof(GPUGLTFMaterial, roughnessTexID) == 72);
static_assert(offsetof(GPUGLTFMaterial, aoTexID) == 76);

static_assert(sizeof(GPUTonemapPushConstants) == 32);
static_assert(sizeof(GPUBloomPushConstants) == 32);
static_assert(sizeof(GPUDepthPyramidPushConstants) == 24);

static_assert(sizeof(GPUSceneData) == 640);
static_assert(offsetof(GPUSceneData, clusterParams) == 624);
static_assert(offsetof(GPUSceneData, view) == 0);
static_assert(offsetof(GPUSceneData, proj) == 64);
static_assert(offsetof(GPUSceneData, viewproj) == 128);
static_assert(offsetof(GPUSceneData, ambientColor) == 192);
static_assert(offsetof(GPUSceneData, sunlightDirection) == 208);
static_assert(offsetof(GPUSceneData, sunlightColor) == 224);
static_assert(offsetof(GPUSceneData, frustumPlanes) == 240);
static_assert(offsetof(GPUSceneData, lightCount) == 336);
static_assert(offsetof(GPUSceneData, cascadeViewProj) == 352);
static_assert(offsetof(GPUSceneData, cascadeSplits) == 544);
static_assert(offsetof(GPUSceneData, cascadeTexelSize) == 560);
static_assert(offsetof(GPUSceneData, cascadeDepthBias) == 576);
static_assert(offsetof(GPUSceneData, shadowLightIndex) == 340);
static_assert(offsetof(GPUSceneData, shadowTexIDs) == 592);
static_assert(offsetof(GPUSceneData, shadowEnabled) == 604);
static_assert(offsetof(GPUSceneData, shadowNormalBiasTexels) == 608);
static_assert(sizeof(GPUShadowPushConstants) == 64);

static_assert(sizeof(GPUCluster) == 4 * (1 + MAX_LIGHTS_PER_CLUSTER));
static_assert(sizeof(GPULight) == 64);
static_assert(offsetof(GPULight, position) == 0);
static_assert(offsetof(GPULight, range) == 12);
static_assert(offsetof(GPULight, direction) == 16);
static_assert(offsetof(GPULight, type) == 28);
static_assert(offsetof(GPULight, color) == 32);
static_assert(offsetof(GPULight, spotScale) == 44);
static_assert(offsetof(GPULight, spotOffset) == 48);
#endif
