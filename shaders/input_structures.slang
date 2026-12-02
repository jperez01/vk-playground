#include "gpu_shared.h"

[[vk::binding(0, 0)]] ConstantBuffer<GPUSceneData> sceneData;

[[vk::binding(1, 0)]] Sampler2D globalTextures[];

[[vk::binding(GLOBAL_BINDING_LIGHTS, 0)]] StructuredBuffer<GPULight> sceneLights;
