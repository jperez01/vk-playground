#include "input_structures.slang"
struct Vertex {
    float3 position;
    float uv_x;
    float3 normal;
    float uv_y;
    float4 color;
};

struct ObjectData {
    float4x4 modelMatrix;
    float4x4 normalMatrix;
    Vertex* vertexBuffer;
    GLTFMaterialData* material;
};
// One entry per drawn surface, indexed by the draw's firstInstance (the surface's slot in draw order).
[[vk::binding(2, 0)]] StructuredBuffer<ObjectData> objects;


struct VertexOutput {
    [[vk::location(0)]] float3 outNormal;
    [[vk::location(1)]] float2 outTexCoords;
    [[vk::location(2)]] nointerpolation int2 outTextureIDs; // x: color, y: metal-rough
    float4 gl_Position : SV_Position;
};

[shader("vertex")]
VertexOutput vertexMain(uint gl_VertexIndex : SV_VertexID, uint objectIndex : SV_StartInstanceLocation) {
    VertexOutput output;
    ObjectData object = objects[objectIndex];
    Vertex currentVertex = object.vertexBuffer[gl_VertexIndex];

    float4 initialPos = float4(currentVertex.position, 1.0f);

    output.gl_Position = mul(mul(sceneData.viewproj, object.modelMatrix), initialPos);
    output.outNormal = mul(object.normalMatrix, float4(currentVertex.normal, 0.0f)).xyz;
    output.outTexCoords = float2(currentVertex.uv_x, currentVertex.uv_y);
    // Read the material once per vertex; the fragment shader gets the texture IDs as flat varyings.
    GLTFMaterialData material = object.material[0];
    output.outTextureIDs = int2(material.colorTexID, material.metalRoughTexID);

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