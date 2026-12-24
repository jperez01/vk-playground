#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

struct Image {
    int width{0};
    int height{0};
    std::vector<uint8_t> rgb;  // 3 bytes per pixel, top row first

    bool operator==(const Image&) const = default;
};

std::optional<Image> readPng(const std::filesystem::path& path);
void writePng(const std::filesystem::path& path, const Image& image);

// The share of pixels, 0 to 1, with a channel that differs by more than `tolerance`. 1 when the sizes differ.
double differingPixels(const Image& a, const Image& b, int tolerance);

// Black where the images match, and brighter where they differ more. Both must have the same size.
Image differenceImage(const Image& a, const Image& b);
