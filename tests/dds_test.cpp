#include <doctest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include <model/dds.h>

#include "test_support.h"

namespace {

// Byte offsets in the file, from the DDS specification.
constexpr size_t kFlags = 8, kHeight = 12, kWidth = 16, kMipCount = 28;
constexpr size_t kPixelFormatFlags = 80, kFourCC = 84, kCaps2 = 112;
constexpr size_t kDxgiFormat = 128, kDimension = 132, kArraySize = 140;
constexpr size_t kHeaderSize = 128, kDx10HeaderSize = 148;

using Bytes = std::vector<unsigned char>;

void put(Bytes& file, size_t offset, uint32_t value) { std::memcpy(file.data() + offset, &value, sizeof(value)); }

Bytes makeDds(const char* fourCC, uint32_t width, uint32_t height, uint32_t mips, size_t dataSize) {
    const size_t headerSize = std::string(fourCC) == "DX10" ? kDx10HeaderSize : kHeaderSize;
    Bytes file(headerSize + dataSize);
    std::memcpy(file.data(), "DDS ", 4);
    put(file, 4, 124);
    put(file, kHeight, height);
    put(file, kWidth, width);
    put(file, kMipCount, mips);
    put(file, kPixelFormatFlags, 0x4);
    std::memcpy(file.data() + kFourCC, fourCC, 4);
    return file;
}

Bytes makeDx10(uint32_t dxgiFormat, uint32_t width, uint32_t height, size_t dataSize) {
    Bytes file = makeDds("DX10", width, height, 1, dataSize);
    put(file, kDxgiFormat, dxgiFormat);
    put(file, kDimension, 3);
    put(file, kArraySize, 1);
    return file;
}

std::optional<DdsInfo> parse(const Bytes& file) {
    return parseDds(file.data(), std::min(file.size(), DDS_MAX_HEADER_SIZE), file.size());
}

}  // namespace

TEST_CASE("dds: a full BC1 mip chain has the right offsets and sizes") {
    const auto info = parse(makeDds("DXT1", 8, 8, 4, 56));
    REQUIRE(info);
    CHECK(info->format == DdsBlockFormat::BC1);
    REQUIRE(info->mips.size() == 4);

    const DdsMip expected[] = {{128, 32, 8, 8}, {160, 8, 4, 4}, {168, 8, 2, 2}, {176, 8, 1, 1}};
    for (size_t i = 0; i < 4; i++) {
        CAPTURE(i);
        CHECK(info->mips[i].offset == expected[i].offset);
        CHECK(info->mips[i].size == expected[i].size);
        CHECK(info->mips[i].width == expected[i].width);
        CHECK(info->mips[i].height == expected[i].height);
    }
}

TEST_CASE("dds: sizes that are not multiples of four round up to whole blocks") {
    const auto info = parse(makeDds("DXT5", 5, 3, 1, 32));
    REQUIRE(info);
    CHECK(info->format == DdsBlockFormat::BC3);
    CHECK(info->mips[0].size == 32);
}

TEST_CASE("dds: a mip count of zero means one level") {
    const auto info = parse(makeDds("DXT1", 4, 4, 0, 8));
    REQUIRE(info);
    CHECK(info->mips.size() == 1);
}

TEST_CASE("dds: DX10 files start their data after the longer header") {
    const auto info = parse(makeDx10(98, 4, 4, 16));  // DXGI_FORMAT_BC7_UNORM
    REQUIRE(info);
    CHECK(info->format == DdsBlockFormat::BC7);
    CHECK(info->mips[0].offset == kDx10HeaderSize);
    CHECK(info->mips[0].size == 16);
}

TEST_CASE("dds: broken and unsupported files are rejected") {
    Bytes file = makeDds("DXT1", 8, 8, 4, 56);
    REQUIRE(parse(file));

    SUBCASE("wrong magic") { file[0] = 'X'; }
    SUBCASE("wrong header size") { put(file, 4, 100); }
    SUBCASE("ends inside the header") { file.resize(64); }
    SUBCASE("last mip cut short") { file.pop_back(); }
    SUBCASE("zero width") { put(file, kWidth, 0); }
    SUBCASE("cube map") { put(file, kCaps2, 0x200); }
    SUBCASE("volume texture") { put(file, kFlags, 0x800000); }
    SUBCASE("not block-compressed") { put(file, kPixelFormatFlags, 0x40); }
    SUBCASE("unknown format") { std::memcpy(file.data() + kFourCC, "ABCD", 4); }
    CHECK_FALSE(parse(file));
}

TEST_CASE("dds: sizes and mip counts no image can have are rejected") {
    // The size math used to overflow here, so these passed the file size check.
    CHECK_FALSE(parse(makeDds("DXT1", 0xFFFFFFFF, 0xFFFFFFFF, 1, 64)));
    CHECK_FALSE(parse(makeDds("DXT1", 0xFFFFFFFF, 4, 1, 64)));
    CHECK_FALSE(parse(makeDds("DXT1", 4, 0xFFFFFFFF, 1, 64)));

    // These files do hold all the data they claim to.
    CHECK_FALSE(parse(makeDds("DXT1", 16388, 4, 1, 4097 * 8)));
    CHECK_FALSE(parse(makeDds("DXT1", 4, 4, 4, 4 * 8)));
    CHECK_FALSE(parse(makeDds("DXT1", 8, 2, 5, 6 * 8)));
}

TEST_CASE("dds: the largest size and longest mip chain are accepted") {
    const auto largest = parse(makeDds("DXT1", 16384, 4, 1, 4096 * 8));
    REQUIRE(largest);
    CHECK(largest->width == 16384);

    const auto wide = parse(makeDds("DXT1", 8, 2, 4, 5 * 8));  // 8x2, 4x1, 2x1, 1x1
    REQUIRE(wide);
    CHECK(wide->mips.size() == 4);
    CHECK(wide->mips.back().width == 1);
    CHECK(wide->mips.back().height == 1);
}

TEST_CASE("dds: unsupported DX10 files are rejected") {
    Bytes file = makeDx10(98, 4, 4, 16);
    REQUIRE(parse(file));

    SUBCASE("texture array") { put(file, kArraySize, 2); }
    SUBCASE("not a 2D texture") { put(file, kDimension, 4); }
    SUBCASE("format that is not block-compressed") { put(file, kDxgiFormat, 28); }
    SUBCASE("ends inside the DX10 header") { file.resize(kHeaderSize + 4); }
    CHECK_FALSE(parse(file));
}

TEST_CASE("dds: the average color is taken in linear space") {
    const TempDir dir;
    // One 4x4 block: white and black endpoints, top half white, bottom half black.
    Bytes file = makeDds("DXT1", 4, 4, 1, 8);
    const unsigned char block[8] = {0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00, 0x55, 0x55};
    std::copy(std::begin(block), std::end(block), file.begin() + kHeaderSize);

    const auto color = ddsAverageLinearColor(dir.write("half.dds", file.data(), file.size()));
    REQUIRE(color);
    for (const float channel : *color) CHECK(channel == doctest::Approx(0.5f));
}

TEST_CASE("dds: the average color ignores padding texels outside a small mip") {
    const TempDir dir;
    // 1x1 image: the only real texel is red, the padding is blue.
    Bytes file = makeDds("DXT1", 1, 1, 1, 8);
    const unsigned char block[8] = {0x00, 0xF8, 0x1F, 0x00, 0x54, 0x55, 0x55, 0x55};
    std::copy(std::begin(block), std::end(block), file.begin() + kHeaderSize);

    const auto color = ddsAverageLinearColor(dir.write("red.dds", file.data(), file.size()));
    REQUIRE(color);
    CHECK((*color)[0] == doctest::Approx(1.f));
    CHECK((*color)[1] == doctest::Approx(0.f));
    CHECK((*color)[2] == doctest::Approx(0.f));
}

TEST_CASE("dds: there is no average color for missing files or other formats") {
    const TempDir dir;
    CHECK_FALSE(ddsAverageLinearColor(dir.file("missing.dds")));
    const Bytes bc7 = makeDx10(98, 4, 4, 16);
    CHECK_FALSE(ddsAverageLinearColor(dir.write("bc7.dds", bc7.data(), bc7.size())));
}
