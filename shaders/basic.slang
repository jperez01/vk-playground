#include "input_structures.slang"
[[vk::binding(GLOBAL_BINDING_CLUSTERS, 0)]] StructuredBuffer<GPUCluster> clusters;
// One entry per object, indexed by the draw's firstInstance (the object id).
[[vk::binding(GLOBAL_BINDING_OBJECTS, 0)]] StructuredBuffer<GPUObjectData> objects;

static const float PI = 3.14159265359;

struct VertexOutput {
    [[vk::location(0)]] float3 outNormal;
    [[vk::location(1)]] float2 outTexCoords;
    [[vk::location(2)]] nointerpolation int4 outTextureIDs; // x: color, y: metal-rough, z: normal (-1: none), w: flags
    [[vk::location(3)]] float3 outWorldPos;
    [[vk::location(4)]] nointerpolation float4 outMetalRoughFactors; // metal_rough_factors
    [[vk::location(5)]] nointerpolation int4 outExtraTextureIDs; // x: emissive, y: metallic, z: roughness, w: occlusion (-1: none)
    [[vk::location(6)]] nointerpolation float3 outEmissive;
    [[vk::location(7)]] float4 outColorFactor; // base color factor times vertex color
    [[vk::location(8)]] nointerpolation float outAlphaCutoff;
    [[vk::location(9)]] nointerpolation uint outMirrored; // the transform flips winding
    float4 gl_Position : SV_Position;
};

[shader("vertex")]
VertexOutput vertexMain(uint gl_VertexIndex : SV_VertexID, uint objectIndex : SV_StartInstanceLocation) {
    VertexOutput output;
    GPUObjectData object = objects[objectIndex];
    Vertex currentVertex = object.vertexBuffer[gl_VertexIndex];

    float4 initialPos = float4(currentVertex.position, 1.0f);
    float4 worldPos = mul(object.worldMatrix, initialPos);

    output.gl_Position = mul(sceneData.viewproj, worldPos);
    output.outWorldPos = worldPos.xyz;
    output.outNormal = mul(object.normalMatrix, float4(currentVertex.normal, 0.0f)).xyz;
    output.outTexCoords = float2(currentVertex.uv_x, currentVertex.uv_y);
    // Read the material once per vertex; the fragment shader gets the texture IDs as flat varyings.
    GPUGLTFMaterial materialData = *object.materialBuffer;
    output.outTextureIDs = int4(materialData.colorTexID, materialData.metalRoughTexID, materialData.normalTexID, materialData.flags);
    output.outMetalRoughFactors = materialData.metal_rough_factors;
    output.outExtraTextureIDs = int4(materialData.emissiveTexID, materialData.metallicTexID, materialData.roughnessTexID, materialData.aoTexID);
    output.outEmissive = materialData.emissiveFactors.xyz;
    output.outColorFactor = materialData.colorFactors * currentVertex.color;
    output.outAlphaCutoff = materialData.emissiveFactors.w;
    output.outMirrored = determinant((float3x3)object.worldMatrix) < 0.0f ? 1u : 0u;

    return output;
}

// Tangent-space normal from a two-channel (BC5) map, +green down the image. Texture v grows down the image,
// so the bitangent (direction of increasing v) is already the DirectX green axis.
float3 applyNormalMap(float3 N, float3 worldPos, float2 uv, float2 mapRG, float scale) {
    float3 dp1 = ddx(worldPos);
    float3 dp2 = ddy(worldPos);
    float2 duv1 = ddx(uv);
    float2 duv2 = ddy(uv);

    // Solve dp = T * du + B * dv for the two screen-space edges.
    float det = duv1.x * duv2.y - duv1.y * duv2.x;
    if (abs(det) < 1e-20) return N;
    float3 T = (dp1 * duv2.y - dp2 * duv1.y) / det;
    float3 B = (dp2 * duv1.x - dp1 * duv2.x) / det;
    T = T - N * dot(N, T);
    B = B - N * dot(N, B);
    if (dot(T, T) < 1e-20 || dot(B, B) < 1e-20) return N;
    T = normalize(T);
    B = normalize(B);

    float2 xy = mapRG * 2.0f - 1.0f;
    float z = sqrt(saturate(1.0f - dot(xy, xy)));
    return normalize((T * xy.x + B * xy.y) * scale + N * z);
}

float3 cameraPosition() {
    float3x3 R = (float3x3)sceneData.view;
    float3 t = float3(sceneData.view[0][3], sceneData.view[1][3], sceneData.view[2][3]);
    return -mul(transpose(R), t);
}

// Nearest-sampled depth of cascade `cascade` at uv (reverse depth: larger is closer to the light).
float shadowDepth(int cascade, float2 uv) {
    // The slot ids come from the uniform buffer, so each branch indexes the descriptor array uniformly.
    if (cascade == 0) return globalTextures[sceneData.shadowTexIDs.x].SampleLevel(uv, 0.0f).x;
    if (cascade == 1) return globalTextures[sceneData.shadowTexIDs.y].SampleLevel(uv, 0.0f).x;
    return globalTextures[sceneData.shadowTexIDs.z].SampleLevel(uv, 0.0f).x;
}

// Fraction of the sun's light that reaches worldPos (1 = fully lit), from the cascaded shadow maps.
// N is the geometric normal, L points toward the sun.
float sunShadow(float3 worldPos, float3 N, float3 L) {
    if (sceneData.shadowEnabled == 0) return 1.0f;

    float viewDepth = -mul(sceneData.view, float4(worldPos, 1.0f)).z;
    int cascade = 0;
    if (viewDepth > sceneData.cascadeSplits.x) cascade = 1;
    if (viewDepth > sceneData.cascadeSplits.y) cascade = 2;
    if (viewDepth > sceneData.cascadeSplits.z) return 1.0f;

    // Offset the receiver along its normal, most where the surface grazes the light.
    float NoL = saturate(dot(N, L));
    float texel = sceneData.cascadeTexelSize[cascade];
    float3 p = worldPos + N * (sceneData.shadowNormalBiasTexels * texel * sqrt(saturate(1.0f - NoL * NoL)));
    float4 clip = mul(sceneData.cascadeViewProj[cascade], float4(p, 1.0f));
    float2 uv = clip.xy * 0.5f + 0.5f;
    if (any(uv < 0.0f) || any(uv > 1.0f)) return 1.0f;

    float receiver = clip.z + sceneData.cascadeDepthBias[cascade];
    // Box filter 3 texels wide with bilinear edge weights: compare the 4x4 texels around the point and weight the
    // outer ring by the fractional position, so the result changes smoothly instead of in texel steps.
    float2 texelPos = uv * float(SHADOW_MAP_SIZE) - 0.5f;
    float2 base = floor(texelPos);
    float2 fractional = texelPos - base;
    float lit = 0.0f;
    for (int y = -1; y <= 2; y++) {
        float wy = y == -1 ? 1.0f - fractional.y : (y == 2 ? fractional.y : 1.0f);
        for (int x = -1; x <= 2; x++) {
            float wx = x == -1 ? 1.0f - fractional.x : (x == 2 ? fractional.x : 1.0f);
            float2 tap = (base + float2(x, y) + 0.5f) / float(SHADOW_MAP_SIZE);
            lit += wx * wy * (shadowDepth(cascade, tap) > receiver ? 0.0f : 1.0f);
        }
    }
    return lit / 9.0f;
}

// Shadow term for light `index` (-1: the editor sun); only the light the shadow maps were rendered for is shadowed.
float lightVisibility(int index, float3 worldPos, float3 N, float3 L) {
    return index == sceneData.shadowLightIndex ? sunShadow(worldPos, N, L) : 1.0f;
}

// Radiance arriving from `light` at worldPos (before the BRDF); L points toward the light.
float3 lightRadiance(GPULight light, float3 worldPos, out float3 L) {
    if (light.type == LIGHT_TYPE_DIRECTIONAL) {
        L = -light.direction;
        return light.color;
    }
    float3 toLight = light.position - worldPos;
    float d2 = max(dot(toLight, toLight), 1e-4f);
    L = toLight * rsqrt(d2);
    float r = d2 / (light.range * light.range);
    float window = saturate(1.0f - r * r);
    float attenuation = window * window / d2;
    float cone = saturate(dot(-L, light.direction) * light.spotScale + light.spotOffset);
    return light.color * attenuation * cone * cone;
}

float3 directPBR(float3 N, float3 V, float3 L, float3 albedo, float roughness, float metallic, float3 radiance) {
    float3 H = normalize(V + L);
    float NoL = saturate(dot(N, L));
    float NoV = max(dot(N, V), 1e-4f);
    float NoH = saturate(dot(N, H));
    float VoH = saturate(dot(V, H));

    float a = roughness * roughness;
    float a2 = a * a;
    float d = NoH * NoH * (a2 - 1.0f) + 1.0f;
    float D = a2 / (PI * d * d);
    float k = (roughness + 1.0f) * (roughness + 1.0f) / 8.0f;
    float G = (NoL / (NoL * (1.0f - k) + k)) * (NoV / (NoV * (1.0f - k) + k));
    float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f), albedo, metallic);
    float3 F = F0 + (1.0f - F0) * pow(1.0f - VoH, 5.0f);

    float3 specular = D * G * F / max(4.0f * NoL * NoV, 1e-4f);
    float3 diffuse = albedo * (1.0f - metallic) / PI;
    // Radiance is scaled like the Lambert path (multiplier * color * light), hence the PI.
    return (diffuse + specular) * PI * NoL * radiance;
}

float3 materialEmissive(VertexOutput input) {
    float3 emissive = input.outEmissive;
    if (input.outExtraTextureIDs.x >= 0) emissive *= globalTextures[input.outExtraTextureIDs.x].Sample(input.outTexCoords).xyz;
    return emissive;
}

uint clusterIndex(float2 pixel, float viewDepth) {
    float2 tileSize = sceneData.clusterParams.xy / int2(CLUSTER_COUNT_X, CLUSTER_COUNT_Y);
    uint2 positionTile = uint2(pixel / tileSize);

    float t = log(viewDepth / sceneData.clusterParams.z) / log(sceneData.clusterParams.w / sceneData.clusterParams.z);
    uint depthSlice = uint(t * CLUSTER_COUNT_Z);

    depthSlice = min(depthSlice, CLUSTER_COUNT_Z - 1);
    return positionTile.x + CLUSTER_COUNT_X * (positionTile.y + CLUSTER_COUNT_Y * depthSlice);
}

uint pixelCluster(VertexOutput input) {
    float viewDepth = -mul(sceneData.view, float4(input.outWorldPos, 1.0f)).z;
    return clusterIndex(input.gl_Position.xy, viewDepth);
}

uint shadedLightCount(uint cluster) {
    return sceneData.clusterShading != 0 ? min(clusters[cluster].count, MAX_LIGHTS_PER_CLUSTER) : sceneData.lightCount;
}

uint shadedLightIndex(uint cluster, uint n) {
    return sceneData.clusterShading != 0 ? clusters[cluster].lightIndices[n] : n;
}

float3 shadePBR(VertexOutput input, float3 albedo, float3 N) {
    float3 orm = globalTextures[input.outTextureIDs.y].Sample(input.outTexCoords).xyz;
    float occlusion = (input.outTextureIDs.w & MATERIAL_FLAG_GLTF_MAPS) != 0 ? 1.0f : orm.x;
    float roughnessSample = orm.y;
    float metallicSample = orm.z;
    // Separate single-channel maps replace the matching ORM channel.
    if (input.outExtraTextureIDs.y >= 0) metallicSample = globalTextures[input.outExtraTextureIDs.y].Sample(input.outTexCoords).x;
    if (input.outExtraTextureIDs.z >= 0) roughnessSample = globalTextures[input.outExtraTextureIDs.z].Sample(input.outTexCoords).x;
    if (input.outExtraTextureIDs.w >= 0) occlusion = globalTextures[input.outExtraTextureIDs.w].Sample(input.outTexCoords).x;
    occlusion = lerp(1.0f, occlusion, input.outMetalRoughFactors.w);
    float roughness = clamp(roughnessSample * input.outMetalRoughFactors.y, 0.045f, 1.0f);
    float metallic = saturate(metallicSample * input.outMetalRoughFactors.x);

    float3 V = normalize(cameraPosition() - input.outWorldPos);
    float3 Lsun = normalize(-sceneData.sunlightDirection.xyz);
    float3 Ngeo = normalize(input.outNormal);
    float3 direct = directPBR(N, V, Lsun, albedo, roughness, metallic,
        sceneData.sunlightColor.xyz * lightVisibility(-1, input.outWorldPos, Ngeo, Lsun));
    uint cluster = pixelCluster(input);
    uint count = shadedLightCount(cluster);
    for (uint n = 0; n < count; n++) {
        uint i = shadedLightIndex(cluster, n);
        float3 L;
        float3 radiance = lightRadiance(sceneLights[i], input.outWorldPos, L);
        if (all(radiance <= 0.0f)) continue;
        radiance *= lightVisibility((int)i, input.outWorldPos, Ngeo, L);
        direct += directPBR(N, V, L, albedo, roughness, metallic, radiance);
    }

    float3 ambient = lerp(float3(0.08f, 0.08f, 0.09f), float3(0.28f, 0.31f, 0.38f), N.y * 0.5f + 0.5f);
    return direct + ambient * albedo * (1.0f - metallic) * occlusion;
}

float3 clusterDebugColor(uint index) {
    uint hash = (index + 1u) * 2654435761u;
    return float3((hash >> 8) & 255u, (hash >> 16) & 255u, hash >> 24) / 255.0f;
}

// Black: no lights; blue to red: 1 to 16 or more; white: the list is full and drops lights.
float3 lightCountColor(uint count) {
    if (count == 0) return float3(0.0f, 0.0f, 0.0f);
    if (count > MAX_LIGHTS_PER_CLUSTER) return float3(1.0f, 1.0f, 1.0f);
    float t = saturate((count - 1) / 15.0f);
    return saturate(float3(2.0f * t - 1.0f, 1.0f - abs(2.0f * t - 1.0f), 1.0f - 2.0f * t));
}

[shader("fragment")]
void fragmentMain(
    VertexOutput input,
    bool isFrontFace : SV_IsFrontFace,
    out float4 outFragColor : SV_Target0
) {
    float4 baseColor = globalTextures[input.outTextureIDs.x].Sample(input.outTexCoords);
    baseColor *= input.outColorFactor;
    // Cutoff 0 keeps every texel.
    const bool cutOut = baseColor.w < input.outAlphaCutoff;
    const float alpha = (input.outTextureIDs.w & MATERIAL_FLAG_ALPHA_BLEND) != 0 ? baseColor.w : 1.0f;
    // A two-sided surface seen from behind is lit with its normal reversed.
    const bool backFace = (input.outTextureIDs.w & MATERIAL_FLAG_TWO_SIDED) != 0 && isFrontFace == (input.outMirrored != 0);
    const float facing = backFace ? -1.0f : 1.0f;

    if (sceneData.clusterDebugView != CLUSTER_VIEW_OFF) {
        uint index = pixelCluster(input);
        uint clustersPerSlice = CLUSTER_COUNT_X * CLUSTER_COUNT_Y;
        uint shown = sceneData.clusterDebugView == CLUSTER_VIEW_TILES ? index % clustersPerSlice : index / clustersPerSlice;
        outFragColor = float4(clusterDebugColor(shown), 1.0f);
        if (sceneData.clusterDebugView == CLUSTER_VIEW_LIGHT_COUNT) outFragColor.xyz = lightCountColor(clusters[index].count);
        if (cutOut) discard;
        return;
    }

    if ((input.outTextureIDs.w & MATERIAL_FLAG_PBR_TEXTURES) != 0) {
        float3 N = normalize(input.outNormal);
        if (input.outTextureIDs.z >= 0) {
            float2 mapRG = globalTextures[input.outTextureIDs.z].Sample(input.outTexCoords).xy;
            if ((input.outTextureIDs.w & MATERIAL_FLAG_GLTF_MAPS) != 0) mapRG.y = 1.0f - mapRG.y;
            N = applyNormalMap(N, input.outWorldPos, input.outTexCoords, mapRG, input.outMetalRoughFactors.z);
        }
        input.outNormal *= facing;
        outFragColor = float4(shadePBR(input, baseColor.xyz, N * facing) + materialEmissive(input), alpha);
        // Discarding last keeps the derivatives above well defined.
        if (cutOut) discard;
        return;
    }

    input.outNormal *= facing;

    float3 color = baseColor.xyz;
    float3 lightDir = -sceneData.sunlightDirection.xyz;
    float multiplier = max(dot(lightDir, normalize(input.outNormal)), 0.0f);

    float3 Nl = normalize(input.outNormal);
    float3 someColor = multiplier * color * sceneData.sunlightColor.xyz * lightVisibility(-1, input.outWorldPos, Nl, normalize(lightDir));

    uint cluster = pixelCluster(input);
    uint count = shadedLightCount(cluster);
    for (uint n = 0; n < count; n++) {
        uint i = shadedLightIndex(cluster, n);
        float3 L;
        float3 radiance = lightRadiance(sceneLights[i], input.outWorldPos, L);
        if (all(radiance <= 0.0f)) continue;
        radiance *= lightVisibility((int)i, input.outWorldPos, Nl, L);
        someColor += saturate(dot(L, Nl)) * color * radiance;
    }

    outFragColor = float4(someColor + materialEmissive(input), alpha);
    if (cutOut) discard;
}
