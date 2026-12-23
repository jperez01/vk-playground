#include "dds.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>

namespace {

constexpr uint32_t makeFourCC(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | (uint32_t(uint8_t(b)) << 8) | (uint32_t(uint8_t(c)) << 16) |
           (uint32_t(uint8_t(d)) << 24);
}

constexpr uint32_t DDS_MAGIC = makeFourCC('D', 'D', 'S', ' ');
constexpr size_t DDS_HEADER_SIZE = 124;
constexpr size_t DDS_DX10_HEADER_SIZE = 20;

constexpr uint32_t DDPF_FOURCC = 0x4;
constexpr uint32_t DDSCAPS2_CUBEMAP = 0x200;
constexpr uint32_t DDSCAPS2_VOLUME = 0x200000;
constexpr uint32_t DDSD_DEPTH = 0x800000;
constexpr uint32_t DX10_DIMENSION_TEXTURE2D = 3;
constexpr uint32_t MAX_DIMENSION = 16384;  // Direct3D's limit for 2D textures

// Offsets inside the 124-byte DDS_HEADER (after the 4-byte magic).
constexpr size_t OFF_FLAGS = 4, OFF_HEIGHT = 8, OFF_WIDTH = 12, OFF_MIP_COUNT = 24;
constexpr size_t OFF_PIXEL_FORMAT_FLAGS = 76, OFF_FOURCC = 80, OFF_CAPS2 = 108;

uint32_t readU32(const unsigned char* p) {
    uint32_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::optional<DdsBlockFormat> fromFourCC(uint32_t fourCC) {
    if (fourCC == makeFourCC('D', 'X', 'T', '1')) return DdsBlockFormat::BC1;
    if (fourCC == makeFourCC('D', 'X', 'T', '3')) return DdsBlockFormat::BC2;
    if (fourCC == makeFourCC('D', 'X', 'T', '5')) return DdsBlockFormat::BC3;
    if (fourCC == makeFourCC('A', 'T', 'I', '1') || fourCC == makeFourCC('B', 'C', '4', 'U'))
        return DdsBlockFormat::BC4;
    if (fourCC == makeFourCC('A', 'T', 'I', '2') || fourCC == makeFourCC('B', 'C', '5', 'U'))
        return DdsBlockFormat::BC5;
    return std::nullopt;
}

// DXGI_FORMAT values for the BC family (UNORM and SRGB variants map to the same block format).
std::optional<DdsBlockFormat> fromDxgi(uint32_t dxgi) {
    switch (dxgi) {
        case 70:
        case 71:
        case 72:
            return DdsBlockFormat::BC1;
        case 73:
        case 74:
        case 75:
            return DdsBlockFormat::BC2;
        case 76:
        case 77:
        case 78:
            return DdsBlockFormat::BC3;
        case 79:
        case 80:
            return DdsBlockFormat::BC4;
        case 82:
        case 83:
            return DdsBlockFormat::BC5;
        case 97:
        case 98:
        case 99:
            return DdsBlockFormat::BC7;
        default:
            return std::nullopt;
    }
}

size_t blockBytes(DdsBlockFormat format) {
    return (format == DdsBlockFormat::BC1 || format == DdsBlockFormat::BC4) ? 8 : 16;
}

}  // namespace

std::optional<DdsInfo> parseDds(const unsigned char* bytes, size_t headerSize, size_t size) {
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
    if (info.width > MAX_DIMENSION || info.height > MAX_DIMENSION) return std::nullopt;
    const uint32_t mipCount = std::max(1u, readU32(header + OFF_MIP_COUNT));
    const uint32_t fullChain = std::bit_width(std::max(info.width, info.height));  // levels down to 1x1
    if (mipCount > fullChain) return std::nullopt;

    const size_t bytesPerBlock = blockBytes(info.format);
    uint32_t w = info.width, h = info.height;
    size_t offset = dataOffset;
    for (uint32_t level = 0; level < mipCount; level++) {
        const size_t levelSize = size_t((w + 3) / 4) * size_t((h + 3) / 4) * bytesPerBlock;
        if (offset + levelSize > size) return std::nullopt;
        info.mips.push_back({offset, levelSize, w, h});
        offset += levelSize;
        w = std::max(1u, w / 2);
        h = std::max(1u, h / 2);
    }
    return info;
}

VkFormat ddsVkFormat(DdsBlockFormat format, bool srgb) {
    switch (format) {
        case DdsBlockFormat::BC1:
            return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
        case DdsBlockFormat::BC2:
            return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
        case DdsBlockFormat::BC3:
            return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
        case DdsBlockFormat::BC4:
            return VK_FORMAT_BC4_UNORM_BLOCK;
        case DdsBlockFormat::BC5:
            return VK_FORMAT_BC5_UNORM_BLOCK;
        case DdsBlockFormat::BC7:
            return srgb ? VK_FORMAT_BC7_SRGB_BLOCK : VK_FORMAT_BC7_UNORM_BLOCK;
    }
    return VK_FORMAT_UNDEFINED;
}

std::optional<std::array<float, 3>> ddsAverageLinearColor(const std::string& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return std::nullopt;
    const size_t fileSize = static_cast<size_t>(file.tellg());

    unsigned char header[DDS_MAX_HEADER_SIZE];
    const size_t headerSize = std::min(fileSize, DDS_MAX_HEADER_SIZE);
    file.seekg(0);
    file.read(reinterpret_cast<char*>(header), static_cast<std::streamsize>(headerSize));
    const auto info = parseDds(header, headerSize, fileSize);
    if (!info || info->mips.empty()) return std::nullopt;
    // Only the BC1/BC2/BC3 color block is decoded here.
    if (info->format != DdsBlockFormat::BC1 && info->format != DdsBlockFormat::BC2 &&
        info->format != DdsBlockFormat::BC3) {
        return std::nullopt;
    }

    // The smallest mip must be a single block (a complete chain ends at 1x1); its texels are the image's average.
    const DdsMip& smallest = info->mips.back();
    if (smallest.width > 4 || smallest.height > 4) return std::nullopt;
    const size_t colorOffset = smallest.offset + (info->format == DdsBlockFormat::BC1 ? 0 : 8);
    unsigned char block[8];
    file.seekg(static_cast<std::streamoff>(colorOffset));
    file.read(reinterpret_cast<char*>(block), sizeof(block));
    if (!file) return std::nullopt;

    auto unpack565 = [](uint16_t c) {
        return std::array<float, 3>{float((c >> 11) & 31) / 31.f, float((c >> 5) & 63) / 63.f, float(c & 31) / 31.f};
    };
    uint16_t c0, c1;
    std::memcpy(&c0, block, 2);
    std::memcpy(&c1, block + 2, 2);
    const auto p0 = unpack565(c0);
    const auto p1 = unpack565(c1);
    std::array<float, 3> palette[4] = {p0, p1, {}, {}};
    const bool fourColor = info->format != DdsBlockFormat::BC1 || c0 > c1;
    for (int i = 0; i < 3; i++) {
        palette[2][i] = fourColor ? (2.f * p0[i] + p1[i]) / 3.f : (p0[i] + p1[i]) * 0.5f;
        palette[3][i] = fourColor ? (p0[i] + 2.f * p1[i]) / 3.f : 0.f;
    }

    uint32_t indices;
    std::memcpy(&indices, block + 4, 4);
    // Only the texels inside the mip count; the rest of the block is padding. Texture data is sRGB, the shader sees it
    // linear.
    auto srgbToLinear = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
    std::array<float, 3> sum{};
    for (uint32_t y = 0; y < smallest.height; y++) {
        for (uint32_t x = 0; x < smallest.width; x++) {
            const auto& color = palette[(indices >> (2 * (y * 4 + x))) & 3];
            for (int i = 0; i < 3; i++) sum[i] += srgbToLinear(color[i]);
        }
    }
    const float texelCount = static_cast<float>(smallest.width * smallest.height);
    for (int i = 0; i < 3; i++) sum[i] /= texelCount;
    return sum;
}
