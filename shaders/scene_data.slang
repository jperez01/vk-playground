// Scene uniform layout; mirrors GPUSceneData in shared/vk_types.h. Struct only: no bindings, so any shader can include it.
struct SceneData {
    float4x4 view;
    float4x4 proj;
    float4x4 viewproj;
    float4 ambientColor;
    float4 sunlightDirection;
    float4 sunlightColor;
    float4 frustumPlanes[6]; // xyz: inward normal, w: offset (unnormalized)
};
