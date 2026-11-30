#include "scene_data.slang"

[[vk::binding(0, 0)]] ConstantBuffer<SceneData> sceneData;


struct GLTFMaterialData {
    float4 colorFactors;
    float4 metal_rough_factors;
    int colorTexID;
    int metalRoughTexID;
};

[[vk::binding(1, 0)]] Sampler2D globalTextures[];
