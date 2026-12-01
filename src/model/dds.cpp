#include "dds.h"

#include <algorithm>
#include <cstring>

namespace {

constexpr uint32_t makeFourCC(char a, char b, char c, char d)
{
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) | (uint32_t(uint8_t(d)) << 24);
}

constexpr uint32_t DDS_MAGIC = makeFourCC('D', 'D', 'S', ' ');
constexpr size_t DDS_HEADER_SIZE = 124;
constexpr size_t DDS_DX10_HEADER_SIZE = 20;

constexpr uint32_t DDPF_FOURCC = 0x4;
constexpr uint32_t DDSCAPS2_CUBEMAP = 0x200;
constexpr uint32_t DDSCAPS2_VOLUME = 0x200000;
constexpr uint32_t DDSD_DEPTH = 0x800000;
constexpr uint32_t DX10_DIMENSION_TEXTURE2D = 3;

// Offsets inside the 124-byte DDS_HEADER (after the 4-byte magic).
constexpr size_t OFF_FLAGS = 4, OFF_HEIGHT = 8, OFF_WIDTH = 12, OFF_MIP_COUNT = 24;
constexpr size_t OFF_PIXEL_FORMAT_FLAGS = 76, OFF_FOURCC = 80, OFF_CAPS2 = 108;

uint32_t readU32(const unsigned char* p)
{
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::optional<DdsBlockFormat> fromFourCC(uint32_t fourCC)
{
    if (fourCC == makeFourCC('D', 'X', 'T', '1')) return DdsBlockFormat::BC1;
    if (fourCC == makeFourCC('D', 'X', 'T', '3')) return DdsBlockFormat::BC2;
    if (fourCC == makeFourCC('D', 'X', 'T', '5')) return DdsBlockFormat::BC3;
    if (fourCC == makeFourCC('A', 'T', 'I', '1') || fourCC == makeFourCC('B', 'C', '4', 'U')) return DdsBlockFormat::BC4;
    if (fourCC == makeFourCC('A', 'T', 'I', '2') || fourCC == makeFourCC('B', 'C', '5', 'U')) return DdsBlockFormat::BC5;
    return std::nullopt;
}

// DXGI_FORMAT values for the BC family (UNORM and SRGB variants map to the same block format).
std::optional<DdsBlockFormat> fromDxgi(uint32_t dxgi)
{
    switch (dxgi) {
    case 70: case 71: case 72: return DdsBlockFormat::BC1;
    case 73: case 74: case 75: return DdsBlockFormat::BC2;
    case 76: case 77: case 78: return DdsBlockFormat::BC3;
    case 79: case 80: return DdsBlockFormat::BC4;
    case 82: case 83: return DdsBlockFormat::BC5;
    case 97: case 98: case 99: return DdsBlockFormat::BC7;
    default: return std::nullopt;
    }
}

size_t blockBytes(DdsBlockFormat format)
{
    return (format == DdsBlockFormat::BC1 || format == DdsBlockFormat::BC4) ? 8 : 16;
}

} // namespace

std::optional<DdsInfo> parseDds(const unsigned char* bytes, size_t headerSize, size_t size)
{
    if (headerSize < 4 + DDS_HEADER_SIZE || readU32(bytes) != DDS_MAGIC) return std::nullopt;
    const unsigned char* header = bytes + 4;
    if (readU32(header) != DDS_HEADER_SIZE) return std::nullopt;

    if (readU32(header + OFF_CAPS2) & (DDSCAPS2_CUBEMAP | DDSCAPS2_VOLUME)) return std::nullopt;
    if (readU32(header + OFF_FLAGS) & DDSD_DEPTH) return std::nullopt;
    if (!(readU32(header + OFF_PIXEL_FORMAT_FLAGS) & DDPF_FOURCC)) return std::nullopt;

    size_t dataOffset = 4 + DDS_HEADER_SIZE;
    std::optional<DdsBlockFormat> block;
    const uint32_t fourCC = readU32(header + OFF_FOURCC);
    if (fourCC == makeFourCC('D', 'X', '1', '0')) {
        if (headerSize < dataOffset + DDS_DX10_HEADER_SIZE) return std::nullopt;
        const unsigned char* dx10 = bytes + dataOffset;
        const uint32_t arraySize = readU32(dx10 + 12);
        if (readU32(dx10 + 4) != DX10_DIMENSION_TEXTURE2D || arraySize != 1) return std::nullopt;
        block = fromDxgi(readU32(dx10));
        dataOffset += DDS_DX10_HEADER_SIZE;
    } else {
        block = fromFourCC(fourCC);
    }
    if (!block) return std::nullopt;

    DdsInfo info;
    info.format = *block;
    info.width = readU32(header + OFF_WIDTH);
    info.height = readU32(header + OFF_HEIGHT);
    if (info.width == 0 || info.height == 0) return std::nullopt;
    const uint32_t mipCount = std::max(1u, readU32(header + OFF_MIP_COUNT));

    const size_t bytesPerBlock = blockBytes(info.format);
    uint32_t w = info.width, h = info.height;
    size_t offset = dataOffset;
    for (uint32_t level = 0; level < mipCount; level++) {
        const size_t levelSize = size_t((w + 3) / 4) * size_t((h + 3) / 4) * bytesPerBlock;
        if (offset + levelSize > size) return std::nullopt;
        info.mips.push_back({ offset, levelSize, w, h });
        offset += levelSize;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    return info;
}

VkFormat ddsVkFormat(DdsBlockFormat format, bool srgb)
{
    switch (format) {
    case DdsBlockFormat::BC1: return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case DdsBlockFormat::BC2: return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case DdsBlockFormat::BC3: return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case DdsBlockFormat::BC4: return VK_FORMAT_BC4_UNORM_BLOCK;
    case DdsBlockFormat::BC5: return VK_FORMAT_BC5_UNORM_BLOCK;
    case DdsBlockFormat::BC7: return srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    }
    return VK_FORMAT_UNDEFINED;
}
