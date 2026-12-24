#include "gpu_shared.h"

[[vk::binding(0, 0)]] 
Texture2D<float4> drawImage;

[[vk::binding(1, 0)]] 
RWTexture2D<float4> postProcessingImage;

[[vk::binding(2, 0)]]
Sampler2D bloomTexture;

[[vk::push_constant]] ConstantBuffer<GPUTonemapPushConstants> tonemap;

// ACES filmic curve (Stephen Hill's fit of the RRT+ODT): rolls highlights off and keeps saturation.
float3 tonemapACES(float3 color) {
    static const float3x3 inputMat = float3x3(
        0.59719f, 0.35458f, 0.04823f,
        0.07600f, 0.90834f, 0.01566f,
        0.02840f, 0.13383f, 0.83777f);
    static const float3x3 outputMat = float3x3(
        1.60475f, -0.53108f, -0.07367f,
        -0.10208f, 1.10813f, -0.00605f,
        -0.00327f, -0.07276f, 1.07602f);
    float3 v = mul(inputMat, color / 0.6f);
    float3 a = v * (v + 0.0245786f) - 0.000090537f;
    float3 b = v * (0.983729f * v + 0.4329510f) + 0.238081f;
    return saturate(mul(outputMat, a / b));
}

// Khronos PBR Neutral: keeps base colors faithful below the highlight range, compresses the rest.
float3 tonemapKhronosNeutral(float3 color) {
    const float startCompression = 0.8f - 0.04f;
    const float desaturation = 0.15f;
    float x = min(color.r, min(color.g, color.b));
    float offset = x < 0.08f ? x - 6.25f * x * x : 0.04f;
    color -= offset;
    float peak = max(color.r, max(color.g, color.b));
    if (peak < startCompression) return color;
    float d = 1.0f - startCompression;
    float newPeak = 1.0f - d * d / (peak + d - startCompression);
    color *= newPeak / peak;
    float g = 1.0f - 1.0f / (desaturation * (peak - newPeak) + 1.0f);
    return lerp(color, newPeak * float3(1.0f, 1.0f, 1.0f), g);
}

float3 linearToSrgb(float3 c) {
    float3 lo = c * 12.92f;
    float3 hi = 1.055f * pow(max(c, 0.0f), 1.0f / 2.4f) - 0.055f;
    return select(c <= 0.0031308f, lo, hi);
}

[shader("compute")]
[numthreads(16, 16, 1)]
void main(uint3 threadId : SV_DispatchThreadID)
{
    int2 texelCoord = int2(threadId.xy);
    
    // Bounds check to avoid writing outside the image
    uint width, height;
    postProcessingImage.GetDimensions(width, height);
    if (texelCoord.x >= width || texelCoord.y >= height) { return; }

    // Read HDR color; bloom is added before exposure and tone mapping.
    float3 color = drawImage[texelCoord].rgb;
    if (tonemap.bloomIntensity > 0.0f) {
        float2 bloomUv = (float2(texelCoord) + 0.5f) * float2(tonemap.bloomUvPerTexelX, tonemap.bloomUvPerTexelY);
        color += bloomTexture.SampleLevel(bloomUv, 0.0f).rgb * tonemap.bloomIntensity;
    }
    color *= tonemap.exposure;

    // 1. Tone mapping
    if (tonemap.tonemapOperator == TONEMAP_ACES) color = tonemapACES(color);
    else if (tonemap.tonemapOperator == TONEMAP_KHRONOS_NEUTRAL) color = tonemapKhronosNeutral(color);
    else if (tonemap.tonemapOperator == TONEMAP_REINHARD) color = saturate(color / (color + 1.0f));
    else color = saturate(color);

    // 2. sRGB encoding (the swapchain is UNORM)
    color = linearToSrgb(color);

    // Write LDR color
    postProcessingImage[texelCoord] = float4(color, 1.0f);
}