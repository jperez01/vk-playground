// Minimal DDS container parser for block-compressed (BC1-BC5, BC7) 2D textures.
// Only describes the file layout; the caller keeps the bytes and uploads the mips as stored.

#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <array>
#include <string>
#include <vector>

enum class DdsBlockFormat { BC1, BC2, BC3, BC4, BC5, BC7 };

struct DdsMip {
    size_t offset;  // from the start of the file bytes
    size_t size;
    uint32_t width;
    uint32_t height;
};

struct DdsInfo {
    DdsBlockFormat format;
    uint32_t width;
    uint32_t height;
    std::vector<DdsMip> mips;  // mips[0] is the full-resolution level
};

// Largest header: magic (4) + DDS_HEADER (124) + DDS_HEADER_DXT10 (20).
constexpr size_t DDS_MAX_HEADER_SIZE = 148;
// `header` holds the first min(fileSize, DDS_MAX_HEADER_SIZE) bytes of the file. Mip offsets are from the file start;
// returns nothing for unsupported layouts, impossible sizes or mip counts, or when the mip chain does not fit in
// fileSize.
std::optional<DdsInfo> parseDds(const unsigned char* header, size_t headerSize, size_t fileSize);

// Color data is sampled as sRGB; BC4/BC5 have no sRGB variant and ignore `srgb`.
VkFormat ddsVkFormat(DdsBlockFormat format, bool srgb);

// Average color of a BC1/BC2/BC3 file, in linear space, read from its smallest mip. Nothing for other formats
// or unreadable files.
std::optional<std::array<float, 3>> ddsAverageLinearColor(const std::string& path);
