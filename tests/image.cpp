#include "image.h"

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <stdexcept>

// Its own copy: the one in vkguide_shared would make unit_tests need vulkan-1.dll.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STBI_MSC_SECURE_CRT
#include <stb_image_write.h>

std::optional<Image> readPng(const std::filesystem::path& path) {
    Image image;
    int channels = 0;
    const std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> pixels(
        stbi_load(path.string().c_str(), &image.width, &image.height, &channels, 3), stbi_image_free);
    if (!pixels) return std::nullopt;
    image.rgb.assign(pixels.get(), pixels.get() + size_t(image.width) * image.height * 3);
    return image;
}

void writePng(const std::filesystem::path& path, const Image& image) {
    std::filesystem::create_directories(path.parent_path());
    if (!stbi_write_png(path.string().c_str(), image.width, image.height, 3, image.rgb.data(), image.width * 3)) {
        throw std::runtime_error("Cannot write " + path.string());
    }
}

double differingPixels(const Image& a, const Image& b, int tolerance) {
    if (a.width != b.width || a.height != b.height || a.rgb.empty()) return 1.0;
    size_t differing = 0;
    for (size_t i = 0; i < a.rgb.size(); i += 3) {
        const auto differs = [&](size_t channel) {
            return std::abs(a.rgb[i + channel] - b.rgb[i + channel]) > tolerance;
        };
        if (differs(0) || differs(1) || differs(2)) differing++;
    }
    return 3.0 * static_cast<double>(differing) / static_cast<double>(a.rgb.size());
}

Image differenceImage(const Image& a, const Image& b) {
    constexpr int kGain = 10;  // makes small differences visible
    Image out{a.width, a.height, std::vector<uint8_t>(a.rgb.size())};
    for (size_t i = 0; i < out.rgb.size(); i++) {
        out.rgb[i] = static_cast<uint8_t>(std::min(255, std::abs(a.rgb[i] - b.rgb[i]) * kGain));
    }
    return out;
}
