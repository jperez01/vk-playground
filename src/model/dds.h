// Minimal DDS container parser for block-compressed (BC1-BC5, BC7) 2D textures.
// Only describes the file layout; the caller keeps the bytes and uploads the mips as stored.

#pragma once

#include <vulkan/vulkan.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

enum class DdsBlockFormat { BC1, BC2, BC3, BC4, BC5, BC7 };

struct DdsMip {
    size_t offset; // from the start of the file bytes
    size_t size;
    uint32_t width;
    uint32_t height;
};

struct DdsInfo {
    DdsBlockFormat format;
    uint32_t width;
    uint32_t height;
    std::vector<DdsMip> mips; // mips[0] is the full-resolution level
};

// Returns nothing for unsupported layouts (non-BC pixel formats, cube maps, volumes, arrays) or truncated files.
std::optional<DdsInfo> parseDds(const unsigned char* bytes, size_t size);

// Color data is sampled as sRGB; BC4/BC5 have no sRGB variant and ignore `srgb`.
VkFormat ddsVkFormat(DdsBlockFormat format, bool srgb);
