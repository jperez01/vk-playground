#include "input_structures.slang"
// One entry per object, indexed by the draw's firstInstance (the object id).
[[vk::binding(GLOBAL_BINDING_OBJECTS, 0)]] StructuredBuffer<GPUObjectData> objects;

[[vk::push_constant]] ConstantBuffer<GPUShadowPushConstants> shadowPush;

struct ShadowVertexOutput {
    [[vk::location(0)]] float2 outTexCoords;
    [[vk::location(1)]] nointerpolation int2 outMaterial; // x: color texture, y: flags
    float4 gl_Position : SV_Position;
};

[shader("vertex")]
ShadowVertexOutput vertexMain(uint gl_VertexIndex : SV_VertexID, uint objectIndex : SV_StartInstanceLocation) {
    ShadowVertexOutput output;
    GPUObjectData object = objects[objectIndex];
    Vertex currentVertex = object.vertexBuffer[gl_VertexIndex];

    float4 worldPos = mul(object.worldMatrix, float4(currentVertex.position, 1.0f));
    output.gl_Position = mul(shadowPush.lightViewProj, worldPos);
    output.outTexCoords = float2(currentVertex.uv_x, currentVertex.uv_y);
    GPUGLTFMaterial materialData = *object.materialBuffer;
    output.outMaterial = int2(materialData.colorTexID, materialData.flags);
    return output;
}

// Depth comes from the rasterizer; this only cuts out alpha-tested texels, with the same cutoff as basic.slang.
[shader("fragment")]
void fragmentMain(ShadowVertexOutput input) {
    if ((input.outMaterial.y & MATERIAL_FLAG_PBR_TEXTURES) != 0) {
        if (globalTextures[input.outMaterial.x].Sample(input.outTexCoords).w < 0.5f) discard;
    }
}
