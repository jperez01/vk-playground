#include <doctest.h>

#include <filesystem>

#include "image.h"
#include "test_support.h"

namespace {

Image grey(int width, int height) { return {width, height, std::vector<uint8_t>(size_t(width) * height * 3, 100)}; }

}  // namespace

TEST_CASE("image: a pixel differs only when a channel is over the tolerance") {
    const Image a = grey(10, 10);
    Image b = a;
    b.rgb[0] = 105;
    CHECK(differingPixels(a, b, 5) == 0.0);
    b.rgb[0] = 94;
    CHECK(differingPixels(a, b, 5) == doctest::Approx(0.01));
}

TEST_CASE("image: a pixel with several differing channels counts once, the last pixel included") {
    const Image a = grey(10, 10);
    Image b = a;
    b.rgb[297] = b.rgb[298] = b.rgb[299] = 0;
    CHECK(differingPixels(a, b, 5) == doctest::Approx(0.01));
}

TEST_CASE("image: images of different or zero size never match") {
    CHECK(differingPixels(grey(10, 5), grey(5, 10), 255) == 1.0);
    CHECK(differingPixels({}, {}, 255) == 1.0);
}

TEST_CASE("image: a PNG reads back as it was written") {
    const TempDir dir;
    Image image = grey(3, 2);
    for (size_t i = 0; i < image.rgb.size(); i++) image.rgb[i] = static_cast<uint8_t>(i * 14);
    writePng(dir.file("image.png"), image);
    CHECK(readPng(dir.file("image.png")) == image);
    CHECK_FALSE(readPng(dir.file("missing.png")));
}
