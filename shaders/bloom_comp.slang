#include "gpu_shared.h"

[[vk::binding(0, 0)]] Sampler2D srcTexture;
[[vk::binding(1, 0)]] [[vk::image_format("rgba16f")]] RWTexture2D<float4> dstTexture;
[[vk::push_constant]] ConstantBuffer<GPUBloomPushConstants> bloom;

float luma(float3 c) {
    return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

// Keeps only the part of a pixel brighter than the threshold, so ordinary surfaces do not glow.
float3 prefilter(float3 c) {
    float l = luma(c);
    return c * (max(l - bloom.threshold, 0.0f) / max(l, 1e-4f));
}

float3 tap(float2 uv, float2 texel, float2 offset) {
    float3 c = srcTexture.SampleLevel(uv + offset * texel, 0.0f).rgb;
    return bloom.mode == BLOOM_MODE_PREFILTER ? prefilter(c) : c;
}

// Weighted group average; the first pass weights by 1/(1+luma) so single very bright pixels cannot flicker.
float3 groupAverage(float3 a, float3 b, float3 c, float3 d, out float weight) {
    float3 average = (a + b + c + d) * 0.25f;
    weight = bloom.mode == BLOOM_MODE_PREFILTER ? 1.0f / (1.0f + luma(average)) : 1.0f;
    return average;
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= bloom.dstWidth || id.y >= bloom.dstHeight) return;

    uint srcWidth, srcHeight;
    srcTexture.GetDimensions(srcWidth, srcHeight);
    float2 texel = 1.0f / float2(srcWidth, srcHeight);
    float2 uv = (float2(id.xy) + 0.5f) / float2(bloom.dstWidth, bloom.dstHeight) * float2(bloom.srcScaleX, bloom.srcScaleY);

    float3 result;
    if (bloom.mode == BLOOM_MODE_UP) {
        // 3x3 tent filter of the smaller mip, added to this mip's own downsampled content.
        float3 sum = tap(uv, texel, float2(-1, -1)) + tap(uv, texel, float2(1, -1)) + tap(uv, texel, float2(-1, 1)) + tap(uv, texel, float2(1, 1))
            + 2.0f * (tap(uv, texel, float2(0, -1)) + tap(uv, texel, float2(-1, 0)) + tap(uv, texel, float2(1, 0)) + tap(uv, texel, float2(0, 1)))
            + 4.0f * tap(uv, texel, float2(0, 0));
        result = dstTexture[id.xy].rgb + sum / 16.0f;
    } else {
        // 13-tap downsample (Jimenez): a center group and four overlapping corner groups.
        float3 A = tap(uv, texel, float2(-2, -2)), B = tap(uv, texel, float2(0, -2)), C = tap(uv, texel, float2(2, -2));
        float3 D = tap(uv, texel, float2(-1, -1)), E = tap(uv, texel, float2(1, -1));
        float3 F = tap(uv, texel, float2(-2, 0)), G = tap(uv, texel, float2(0, 0)), H = tap(uv, texel, float2(2, 0));
        float3 I = tap(uv, texel, float2(-1, 1)), J = tap(uv, texel, float2(1, 1));
        float3 K = tap(uv, texel, float2(-2, 2)), L = tap(uv, texel, float2(0, 2)), M = tap(uv, texel, float2(2, 2));

        float w0, w1, w2, w3, w4;
        float3 center = groupAverage(D, E, I, J, w0);
        float3 topLeft = groupAverage(A, B, F, G, w1);
        float3 topRight = groupAverage(B, C, G, H, w2);
        float3 bottomLeft = groupAverage(F, G, K, L, w3);
        float3 bottomRight = groupAverage(G, H, L, M, w4);
        w0 *= 0.5f;
        w1 *= 0.125f;
        w2 *= 0.125f;
        w3 *= 0.125f;
        w4 *= 0.125f;
        result = (center * w0 + topLeft * w1 + topRight * w2 + bottomLeft * w3 + bottomRight * w4) / (w0 + w1 + w2 + w3 + w4);
    }
    dstTexture[id.xy] = float4(result, 1.0f);
}
