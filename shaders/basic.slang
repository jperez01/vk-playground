#include "gpu_shared.h"
#include "input_structures.slang"
struct Vertex {
    float3 position;
    float uv_x;
    float3 normal;
    float uv_y;
    float4 color;
};

// One entry per object, indexed by the draw's firstInstance (the object id).
[[vk::binding(GLOBAL_BINDING_OBJECTS, 0)]] StructuredBuffer<GPUObjectData> objects;


struct VertexOutput {
    [[vk::location(0)]] float3 outNormal;
    [[vk::location(1)]] float2 outTexCoords;
    [[vk::location(2)]] nointerpolation int2 outTextureIDs; // x: color, y: metal-rough
    float4 gl_Position : SV_Position;
};

[shader("vertex")]
VertexOutput vertexMain(uint gl_VertexIndex : SV_VertexID, uint objectIndex : SV_StartInstanceLocation) {
    VertexOutput output;
    GPUObjectData object = objects[objectIndex];
    Vertex* vertices = (Vertex*)object.vertexBuffer;
    Vertex currentVertex = vertices[gl_VertexIndex];

    float4 initialPos = float4(currentVertex.position, 1.0f);

    output.gl_Position = mul(mul(sceneData.viewproj, object.worldMatrix), initialPos);
    output.outNormal = mul(object.normalMatrix, float4(currentVertex.normal, 0.0f)).xyz;
    output.outTexCoords = float2(currentVertex.uv_x, currentVertex.uv_y);
    // Read the material once per vertex; the fragment shader gets the texture IDs as flat varyings.
    GLTFMaterialData* material = (GLTFMaterialData*)object.materialBuffer;
    GLTFMaterialData materialData = material[0];
    output.outTextureIDs = int2(materialData.colorTexID, materialData.metalRoughTexID);

    return output;
}

[shader("fragment")]
void fragmentMain(
    VertexOutput input,
    out float4 outFragColor : SV_Target0
) {
    float3 color = globalTextures[input.outTextureIDs.x].Sample(input.outTexCoords).xyz;
    float3 normal = globalTextures[input.outTextureIDs.y].Sample(input.outTexCoords).xyz;
    float3 lightDir = -sceneData.sunlightDirection.xyz;
    float multiplier = dot(lightDir, normalize(input.outNormal));

    float3 someColor = multiplier * color * sceneData.sunlightColor.xyz;

    outFragColor = float4(someColor, 1.0f);
}