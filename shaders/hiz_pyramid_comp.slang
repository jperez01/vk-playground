#include "gpu_shared.h"

// GPUDepthPyramidPushConstants (gpu_shared.h): viewportExtent, paddedExtent, mipCount (total mips in the pyramid), and
// baseMip (first mip this pass writes: 0 reads geometryDepth, otherwise pyramidMips[baseMip - 1]).

static const uint TileSize = 64;
static const uint MipsPerPass = 6; // log2(TileSize): 64 -> 1 within one group. Keep in sync with TileSize.
static const uint MaxPyramidMips = 12; // Full chain for padded extents up to 4096 per axis.

[[vk::binding(0, 0)]]
Texture2D<float> geometryDepth;

[[vk::binding(1, 0)]]
[[vk::image_format("r32f")]]
RWTexture2D<float> pyramidMips[MaxPyramidMips];

[[vk::push_constant]]
ConstantBuffer<GPUDepthPyramidPushConstants> params;

static const uint tileDimension = 16;
groupshared float sharedMipDepth[2][tileDimension][tileDimension];

// Extent of the source this pass reduces. Mip m has extent paddedExtent >> (m + 1), so the source
// mip (baseMip - 1) has paddedExtent >> baseMip. For baseMip == 0 this is the padded depth extent.
uint2 sourceExtent()
{
    return params.paddedExtent >> params.baseMip;
}

// pixel is in the logical padded source, before any downsampling.
float loadSourceDepth(uint2 pixel)
{
    if (params.baseMip == 0)
    {
        if (any(pixel >= params.viewportExtent))
            return 0.0f; // Far depth in reversed Z.

        return geometryDepth.Load(int3(int2(pixel), 0));
    }

    if (any(pixel >= sourceExtent()))
        return 0.0f;

    return pyramidMips[params.baseMip - 1][pixel];
}

[shader("compute")]
[numthreads(256, 1, 1)]
void main(uint3 groupId : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint2 tileOrigin = groupId.xy * TileSize;
    if (any(tileOrigin >= sourceExtent())) return;

    uint2 laneId = uint2(lane % 16, lane / 16);
    uint2 currentSourceLaneOrigin = tileOrigin + laneId * 4;

    // Your code: use lane and tileOrigin to reduce this tile and
    // write the portion of each output mip that this group owns.
    uint2 destinationPatchCoords = tileOrigin / 2 + laneId * uint2(2, 2);

    uint2 destinationExtents = max(1, params.paddedExtent >> (params.baseMip + 1));

    float mip1Depth = 1.0f; // Near depth in reversed Z: identity for min.
    for (uint i = 0; i <= 1; i++) {
        for (uint j = 0; j <= 1; j++) {
            uint2 sourceCoords = currentSourceLaneOrigin + uint2(i, j) * 2;
            float p00, p10, p01, p11;
            p00 = loadSourceDepth(sourceCoords);
            p10 = loadSourceDepth(sourceCoords + uint2(0, 1));
            p01 = loadSourceDepth(sourceCoords + uint2(1, 0));
            p11 = loadSourceDepth(sourceCoords + uint2(1, 1));
            float minDepth = min(min(p00, p01), min(p10, p11));
            mip1Depth = min(mip1Depth, minDepth);
            if (any(destinationPatchCoords + uint2(i, j) >= destinationExtents)) continue;
            pyramidMips[params.baseMip][destinationPatchCoords + uint2(i, j)] = minDepth;
        }
    }

    // Mip baseMip + 1: this lane's four mip baseMip values are its own 2x2 patch, so no cross-lane read.
    // The loop's first level (baseMip + 2) reads buffer ((baseMip + 2) & 1) ^ 1, so publish there.
    sharedMipDepth[(params.baseMip & 1) ^ 1][laneId.x][laneId.y] = mip1Depth;
    uint2 mip1Coords = groupId.xy * tileDimension + laneId;
    if (params.baseMip + 1 < params.mipCount && all(mip1Coords < max(1, params.paddedExtent >> (params.baseMip + 2))))
        pyramidMips[params.baseMip + 1][mip1Coords] = mip1Depth;
    GroupMemoryBarrierWithGroupSync();

    uint level = params.baseMip + 2; // Absolute mip number.
    uint lastLevel = min(params.mipCount, params.baseMip + MipsPerPass); // Exclusive.
    uint currentTileSize = TileSize >> 2; // 16: source tile size, relative to this pass.
    while (level < lastLevel) {
        uint2 destinationTileSize = currentTileSize / 2;
        if (all(laneId < destinationTileSize)) {
            float p00, p10, p01, p11;
            uint writeBuf = level & 1;
            uint readBuf = writeBuf ^ 1;

            uint2 readCoords = 2 * laneId;
            p00 = sharedMipDepth[readBuf][readCoords.x][readCoords.y];
            p10 = sharedMipDepth[readBuf][readCoords.x+1][readCoords.y];
            p01 = sharedMipDepth[readBuf][readCoords.x][readCoords.y+1];
            p11 = sharedMipDepth[readBuf][readCoords.x+1][readCoords.y+1];

            float minDepth = min(min(p00, p10), min(p01, p11));
            uint2 destinationCoords = groupId.xy * destinationTileSize + laneId;

            if (all(destinationCoords < max(1, params.paddedExtent >> (level+1))))
                pyramidMips[level][destinationCoords] = minDepth;
            sharedMipDepth[writeBuf][laneId.x][laneId.y] = minDepth;
        }

        GroupMemoryBarrierWithGroupSync();
        currentTileSize /= 2;
        level++;
    }
}
