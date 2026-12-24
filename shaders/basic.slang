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
    [[vk::location(7)]] float4 outColorFactor;
    [[vk::location(8)]] nointerpolation float outAlphaCutoff;
    [[vk::location(9)]] nointerpolation uint outMirrored;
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

// False where no shadow map covers worldPos. N is the geometric normal, L points toward the sun.
bool findShadowTexel(float3 worldPos, float3 N, float3 L, out int cascade, out float2 uv, out float receiver) {
    cascade = 0;
    uv = float2(0.0f);
    receiver = 0.0f;
    if (sceneData.shadowEnabled == 0) return false;

    float viewDepth = -mul(sceneData.view, float4(worldPos, 1.0f)).z;
    if (viewDepth > sceneData.cascadeSplits.x) cascade = 1;
    if (viewDepth > sceneData.cascadeSplits.y) cascade = 2;
    if (viewDepth > sceneData.cascadeSplits.z) return false;

    // Offset the receiver along its normal, most where the surface grazes the light.
    float NoL = saturate(dot(N, L));
    float texel = sceneData.cascadeTexelSize[cascade];
    float3 p = worldPos + N * (sceneData.shadowNormalBiasTexels * texel * sqrt(saturate(1.0f - NoL * NoL)));
    float4 clip = mul(sceneData.cascadeViewProj[cascade], float4(p, 1.0f));
    uv = clip.xy * 0.5f + 0.5f;
    receiver = clip.z + sceneData.cascadeDepthBias[cascade];
    return all(uv >= 0.0f) && all(uv <= 1.0f);
}

// Fraction of the sun's light that reaches worldPos (1 = fully lit), from the cascaded shadow maps.
float sunShadow(float3 worldPos, float3 N, float3 L) {
    int cascade;
    float2 uv;
    float receiver;
    if (!findShadowTexel(worldPos, N, L, cascade, uv, receiver)) return 1.0f;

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

// A material's values at one pixel, as the lighting uses them. The view modes show these same values.
struct Surface {
    float3 albedo;
    float alpha;             // 1 unless the material blends
    float3 geometricNormal;  // interpolated vertex normal; both normals point toward the viewer on back faces
    float3 normal;           // with the normal map applied
    float occlusion;
    float roughness;
    float metallic;
    float3 emissive;
};

// `cutOut` is returned instead of discarding here, so that the caller can discard after its last derivative.
Surface readSurface(VertexOutput input, bool isFrontFace, out bool cutOut) {
    const int flags = input.outTextureIDs.w;
    const float2 uv = input.outTexCoords;
    const float4 baseColor = globalTextures[input.outTextureIDs.x].Sample(uv) * input.outColorFactor;
    cutOut = baseColor.w < input.outAlphaCutoff;
    const bool backFace = (flags & MATERIAL_FLAG_TWO_SIDED) != 0 && isFrontFace == (input.outMirrored != 0);
    const float facing = backFace ? -1.0f : 1.0f;

    Surface surface;
    surface.albedo = baseColor.xyz;
    surface.alpha = (flags & MATERIAL_FLAG_ALPHA_BLEND) != 0 ? baseColor.w : 1.0f;

    float3 N = normalize(input.outNormal);
    surface.geometricNormal = N * facing;
    // Materials without PBR textures are lit with the vertex normal only.
    if ((flags & MATERIAL_FLAG_PBR_TEXTURES) != 0 && input.outTextureIDs.z >= 0) {
        float2 mapRG = globalTextures[input.outTextureIDs.z].Sample(uv).xy;
        if ((flags & MATERIAL_FLAG_GLTF_MAPS) != 0) mapRG.y = 1.0f - mapRG.y;
        N = applyNormalMap(N, input.outWorldPos, uv, mapRG, input.outMetalRoughFactors.z);
    }
    surface.normal = N * facing;

    const float3 orm = globalTextures[input.outTextureIDs.y].Sample(uv).xyz;
    float occlusion = (flags & MATERIAL_FLAG_GLTF_MAPS) != 0 ? 1.0f : orm.x;
    float roughnessSample = orm.y;
    float metallicSample = orm.z;
    // Separate single-channel maps replace the matching ORM channel.
    if (input.outExtraTextureIDs.y >= 0) metallicSample = globalTextures[input.outExtraTextureIDs.y].Sample(uv).x;
    if (input.outExtraTextureIDs.z >= 0) roughnessSample = globalTextures[input.outExtraTextureIDs.z].Sample(uv).x;
    if (input.outExtraTextureIDs.w >= 0) occlusion = globalTextures[input.outExtraTextureIDs.w].Sample(uv).x;
    surface.occlusion = lerp(1.0f, occlusion, input.outMetalRoughFactors.w);
    surface.roughness = clamp(roughnessSample * input.outMetalRoughFactors.y, 0.045f, 1.0f);
    surface.metallic = saturate(metallicSample * input.outMetalRoughFactors.x);

    surface.emissive = input.outEmissive;
    if (input.outExtraTextureIDs.x >= 0) surface.emissive *= globalTextures[input.outExtraTextureIDs.x].Sample(uv).xyz;
    return surface;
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

float3 shadePBR(VertexOutput input, Surface surface) {
    float3 N = surface.normal;
    float3 V = normalize(cameraPosition() - input.outWorldPos);
    float3 Lsun = normalize(-sceneData.sunlightDirection.xyz);
    float3 Ngeo = surface.geometricNormal;
    float3 direct = directPBR(N, V, Lsun, surface.albedo, surface.roughness, surface.metallic,
        sceneData.sunlightColor.xyz * lightVisibility(-1, input.outWorldPos, Ngeo, Lsun));
    uint cluster = pixelCluster(input);
    uint count = shadedLightCount(cluster);
    for (uint n = 0; n < count; n++) {
        uint i = shadedLightIndex(cluster, n);
        float3 L;
        float3 radiance = lightRadiance(sceneLights[i], input.outWorldPos, L);
        if (all(radiance <= 0.0f)) continue;
        radiance *= lightVisibility((int)i, input.outWorldPos, Ngeo, L);
        direct += directPBR(N, V, L, surface.albedo, surface.roughness, surface.metallic, radiance);
    }

    float3 ambient = lerp(float3(0.08f, 0.08f, 0.09f), float3(0.28f, 0.31f, 0.38f), N.y * 0.5f + 0.5f);
    return direct + ambient * surface.albedo * (1.0f - surface.metallic) * surface.occlusion;
}

// Materials without PBR textures: diffuse light only.
float3 shadeDiffuse(VertexOutput input, Surface surface) {
    float3 N = surface.geometricNormal;
    float3 lightDir = -sceneData.sunlightDirection.xyz;
    float3 direct = max(dot(lightDir, N), 0.0f) * surface.albedo * sceneData.sunlightColor.xyz
        * lightVisibility(-1, input.outWorldPos, N, normalize(lightDir));

    uint cluster = pixelCluster(input);
    uint count = shadedLightCount(cluster);
    for (uint n = 0; n < count; n++) {
        uint i = shadedLightIndex(cluster, n);
        float3 L;
        float3 radiance = lightRadiance(sceneLights[i], input.outWorldPos, L);
        if (all(radiance <= 0.0f)) continue;
        radiance *= lightVisibility((int)i, input.outWorldPos, N, L);
        direct += saturate(dot(L, N)) * surface.albedo * radiance;
    }
    return direct;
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

// Undoes the sRGB encoding at the end of the frame, so that a data value of 0.5 is shown as 128 of 255.
float3 displayValue(float3 value) {
    float3 lo = value / 12.92f;
    float3 hi = pow((value + 0.055f) / 1.055f, 2.4f);
    return select(value <= 0.04045f, lo, hi);
}

float3 shadowCascadeColor(float3 worldPos, float3 N) {
    const int light = sceneData.shadowLightIndex;
    const float3 L = normalize(light < 0 ? -sceneData.sunlightDirection.xyz : -sceneLights[light].direction);
    int cascade;
    float2 uv;
    float receiver;
    if (!findShadowTexel(worldPos, N, L, cascade, uv, receiver)) return float3(0.5f);
    const float3 color = float3(cascade == 0, cascade == 1, cascade == 2);
    return color * lerp(0.2f, 1.0f, sunShadow(worldPos, N, L));
}

// Green: one texel per pixel; blue: a quarter or less; red: four or more, measured along one axis.
float3 textureDensityColor(int textureID, float2 uv) {
    uint width, height;
    globalTextures[textureID].GetDimensions(width, height);
    // Materials without a texture use a single white texel.
    if (width * height == 1) return float3(0.5f);
    const float2 size = float2(width, height);
    const float2 dx = ddx(uv) * size;
    const float2 dy = ddy(uv) * size;
    const float texelsPerPixel = sqrt(abs(dx.x * dy.y - dx.y * dy.x));
    const float t = clamp(log2(max(texelsPerPixel, 1e-6f)) / 2.0f, -1.0f, 1.0f);
    return float3(max(t, 0.0f), 1.0f - abs(t), max(-t, 0.0f));
}

// The picture for the view modes that show a value instead of lighting.
float3 viewModeColor(VertexOutput input, Surface surface) {
    const uint clustersPerSlice = CLUSTER_COUNT_X * CLUSTER_COUNT_Y;
    switch (sceneData.viewMode) {
        // Colors keep the encoding.
        case VIEW_MODE_BASE_COLOR: return surface.albedo;
        case VIEW_MODE_EMISSIVE: return surface.emissive;
        case VIEW_MODE_NORMAL: return displayValue(surface.normal * 0.5f + 0.5f);
        case VIEW_MODE_ROUGHNESS: return displayValue(float3(surface.roughness));
        case VIEW_MODE_METALNESS: return displayValue(float3(surface.metallic));
        case VIEW_MODE_OCCLUSION: return displayValue(float3(surface.occlusion));
        case VIEW_MODE_VERTEX_NORMAL: return displayValue(surface.geometricNormal * 0.5f + 0.5f);
        case VIEW_MODE_UV: return displayValue(float3(frac(input.outTexCoords), 0.0f));
        case VIEW_MODE_TEXTURE_DENSITY: return displayValue(textureDensityColor(input.outTextureIDs.x, input.outTexCoords));
        case VIEW_MODE_DEPTH: {
            // White at the near plane, black at the far plane. Logarithmic, because the far plane is very distant.
            const float near = sceneData.clusterParams.z;
            const float far = sceneData.clusterParams.w;
            const float viewDepth = -mul(sceneData.view, float4(input.outWorldPos, 1.0f)).z;
            return displayValue(float3(saturate(1.0f - log(viewDepth / near) / log(far / near))));
        }
        case VIEW_MODE_WIREFRAME: return displayValue(float3(0.85f));
        case VIEW_MODE_SHADOW_CASCADES: return displayValue(shadowCascadeColor(input.outWorldPos, surface.geometricNormal));
        case VIEW_MODE_CLUSTER_TILES: return displayValue(clusterDebugColor(pixelCluster(input) % clustersPerSlice));
        case VIEW_MODE_CLUSTER_SLICES: return displayValue(clusterDebugColor(pixelCluster(input) / clustersPerSlice));
        case VIEW_MODE_CLUSTER_LIGHTS: return displayValue(lightCountColor(clusters[pixelCluster(input)].count));
        default: return float3(1.0f, 0.0f, 1.0f);
    }
}

[shader("fragment")]
void fragmentMain(
    VertexOutput input,
    bool isFrontFace : SV_IsFrontFace,
    out float4 outFragColor : SV_Target0
) {
    bool cutOut;
    Surface surface = readSurface(input, isFrontFace, cutOut);
    if (sceneData.viewMode == VIEW_MODE_LIGHTING_ONLY) {
        surface.albedo = float3(0.5f);
        surface.metallic = 0.0f;
        surface.emissive = float3(0.0f);
    }

    if (sceneData.viewMode != VIEW_MODE_LIT && sceneData.viewMode != VIEW_MODE_LIGHTING_ONLY) {
        // Blended surfaces show their own values, not a mix with what is behind them.
        outFragColor = float4(viewModeColor(input, surface), 1.0f);
    } else {
        const bool pbr = (input.outTextureIDs.w & MATERIAL_FLAG_PBR_TEXTURES) != 0;
        float3 color;
        if (pbr) color = shadePBR(input, surface);
        else color = shadeDiffuse(input, surface);
        outFragColor = float4(color + surface.emissive, surface.alpha);
    }
    // Discarding last keeps the derivatives above well defined. Wireframe shows every triangle, cut out or not.
    if (cutOut && sceneData.viewMode != VIEW_MODE_WIREFRAME) discard;
}
