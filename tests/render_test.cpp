// Runs the renderer in a hidden window with Vulkan validation on. Every test fails on any validation error, including
// errors from shutdown.
#include <doctest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <SDL.h>
#include <glm/gtc/packing.hpp>
#include <imgui.h>

#include <vk_engine.h>
#include <vk_resources.h>

#include "image.h"
#include "test_support.h"

namespace {

std::string assetPath(const std::string& name) {
    return std::filesystem::absolute(std::filesystem::path(TEST_ASSETS) / name).lexically_normal().string();
}

// AlphaBlendModeTest.glb: opaque, blended and alpha-tested materials.
constexpr int kModelTextures = 4;
constexpr int kModelSurfaces = 9;
constexpr int kModelTriangles = 61;

// The smallest window the engine allows.
constexpr int kWidth = 640;
constexpr int kHeight = 480;

// How far a picture may be from its approved image: drivers and compilers round differently.
constexpr int kTolerance = 5;  // of 255, per channel
constexpr double kMaxDifferingPixels = 0.001;

class TestRenderer {
public:
    TestRenderer() : engine(std::make_unique<VulkanEngine>()) {
        engine->init({.validation = true, .showWindow = false});
        ImGui::GetIO().IniFilename = nullptr;  // do not read or write the user's layout
        SDL_SetWindowSize(engine->window, kWidth, kHeight);
        engine->resizeRequested = true;
        camera.position = {0.f, 1.f, 7.f};  // sees the whole model
    }
    ~TestRenderer() {
        engine->cleanup();
        CHECK(engine->validationErrors == expectedErrors);
    }
    TestRenderer(const TestRenderer&) = delete;
    TestRenderer& operator=(const TestRenderer&) = delete;

    void drawFrames(int count) {
        const int target = engine->frameNumber + count;
        // The engine skips a frame when it has to recreate the swapchain.
        for (int attempts = 0; engine->frameNumber < target; attempts++) {
            if (attempts > count + 20) throw std::runtime_error("The renderer stopped drawing frames");
            SDL_Event event;
            while (SDL_PollEvent(&event)) {
            }
            engine->run(camera);
        }
    }

    void finishLoading(const std::string& path) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        while (engine->assetStreamer.isLoading(path)) {
            if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("The model did not load in time");
            drawFrames(1);
        }
    }

    void load(const std::string& path) {
        REQUIRE(engine->assetStreamer.requestLoad(path));
        finishLoading(path);
    }
    void load() { load(model); }

    // GPU culling reports its counts a few frames late.
    void checkWholeModelIsDrawn() {
        drawFrames(5);
        CHECK(engine->stats.drawcallCount == kModelSurfaces);
        CHECK(engine->stats.triangleCount == kModelTriangles);
    }

    // The last frame after tone mapping, without the editor panels.
    Image capture() {
        VkDevice device = engine->device;
        VK_CHECK(vkDeviceWaitIdle(device));
        const VkExtent2D size = engine->drawExtent;
        const size_t pixels = size_t(size.width) * size.height;
        const AllocatedBuffer readback =
            vkutil::createBuffer(engine->allocator, pixels * sizeof(uint64_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT);

        const VkCommandPoolCreateInfo poolInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                               .queueFamilyIndex = engine->graphicsQueueFamily};
        VkCommandPool pool = VK_NULL_HANDLE;
        VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &pool));
        const VkCommandBufferAllocateInfo allocateInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                       .commandPool = pool,
                                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                                       .commandBufferCount = 1};
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VK_CHECK(vkAllocateCommandBuffers(device, &allocateInfo, &cmd));
        const VkCommandBufferBeginInfo beginInfo{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                                 .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        VK_CHECK(vkBeginCommandBuffer(cmd, &beginInfo));
        const VkBufferImageCopy region{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                       .imageExtent = {size.width, size.height, 1}};
        // The blit to the window leaves the image in this layout.
        vkCmdCopyImageToBuffer(cmd, engine->postProcessingImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               readback.buffer, 1, &region);
        const VkMemoryBarrier2 toHost{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                      .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                      .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                      .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                      .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &toHost};
        vkCmdPipelineBarrier2(cmd, &dependency);
        VK_CHECK(vkEndCommandBuffer(cmd));
        const VkSubmitInfo submit{
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
        VK_CHECK(vkQueueSubmit(engine->graphicsQueue, 1, &submit, VK_NULL_HANDLE));
        VK_CHECK(vkQueueWaitIdle(engine->graphicsQueue));
        vkDestroyCommandPool(device, pool, nullptr);

        VK_CHECK(vmaInvalidateAllocation(engine->allocator, readback.allocation, 0, VK_WHOLE_SIZE));
        const auto* halves = static_cast<const uint16_t*>(readback.info.pMappedData);
        Image image{static_cast<int>(size.width), static_cast<int>(size.height), {}};
        image.rgb.reserve(pixels * 3);
        for (size_t i = 0; i < pixels; i++) {
            for (size_t channel = 0; channel < 3; channel++) {
                const float value = glm::clamp(glm::unpackHalf1x16(halves[i * 4 + channel]), 0.f, 1.f);
                image.rgb.push_back(static_cast<uint8_t>(std::lround(value * 255.f)));
            }
        }
        return image;
    }

    bool usesCpuDriver() const {
        VkPhysicalDeviceProperties gpu{};
        vkGetPhysicalDeviceProperties(engine->chosenGPU, &gpu);
        return gpu.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
    }

    // Compares the last frame with tests/approved/<name>.png. The approved images come from CI's CPU driver, so other
    // drivers only get a warning.
    void checkPicture(const std::string& name) {
        const Image actual = capture();
        const std::filesystem::path output = std::filesystem::path(RENDER_OUTPUT);
        writePng(output / (name + "-actual.png"), actual);

        const std::optional<Image> approved = readPng(std::filesystem::path(APPROVED_IMAGES) / (name + ".png"));
        REQUIRE_MESSAGE(approved, "No approved image for " << name << ". See docs/TESTING_PLAN.md.");
        REQUIRE(actual.width == approved->width);
        REQUIRE(actual.height == approved->height);
        const double differing = differingPixels(actual, *approved, kTolerance);
        if (differing > kMaxDifferingPixels) {
            writePng(output / (name + "-approved.png"), *approved);
            writePng(output / (name + "-difference.png"), differenceImage(actual, *approved));
        }

        INFO("Pictures are in ", output.string());
        if (usesCpuDriver()) {
            CHECK(differing <= kMaxDifferingPixels);
        } else {
            WARN(differing <= kMaxDifferingPixels);
        }
    }

    // Compares the last frame with a picture from the same run.
    void checkSamePicture(const Image& expected, const std::string& name) {
        const Image actual = capture();
        const double differing = differingPixels(actual, expected, 0);
        if (differing > 0.0) {
            const std::filesystem::path output = std::filesystem::path(RENDER_OUTPUT);
            writePng(output / (name + "-actual.png"), actual);
            writePng(output / (name + "-expected.png"), expected);
            writePng(output / (name + "-difference.png"), differenceImage(actual, expected));
        }
        CAPTURE(name);
        CHECK(differing == 0.0);
    }

    // Draws enough frames for occlusion culling, which uses the last frame's depth, to settle.
    void drawPictureFrames() {
        // Editor helpers are not under test.
        engine->editorGuides.showGrid = false;
        engine->editorGuides.showAxes = false;
        drawFrames(5);
    }

    std::vector<int> takeAllTextureSlots() {
        std::vector<int> slots;
        while (const auto slot = engine->textureSlots.reserve(engine->completedTimelineValue())) slots.push_back(*slot);
        return slots;
    }

    const std::string model = assetPath("AlphaBlendModeTest.glb");
    std::unique_ptr<VulkanEngine> engine;
    Camera camera;
    uint32_t expectedErrors{0};
};

// The share of pixels, 0 to 1, within 2 of `color` in every channel.
double shareOfColor(const Image& image, const std::array<int, 3>& color) {
    size_t matching = 0;
    for (size_t i = 0; i < image.rgb.size(); i += 3) {
        bool matches = true;
        for (size_t channel = 0; channel < 3; channel++) {
            matches &= std::abs(image.rgb[i + channel] - color[channel]) <= 2;
        }
        matching += matches;
    }
    return static_cast<double>(matching) / (static_cast<double>(image.rgb.size()) / 3.0);
}

// Faces the camera. OBJ materials without a texture are plain white.
struct Square {
    std::string name = "square";
    glm::vec2 low{-2.f, -1.f};
    glm::vec2 high{2.f, 3.f};
    float z = 0.f;
    float textureRepeats = 1.f;
    std::string texture;
};

std::string writeSquare(const TempDir& files, const Square& square) {
    std::ostringstream obj;
    obj << "mtllib " << square.name << ".mtl\nusemtl material\nvn 0 0 1\n";
    for (const glm::vec2 corner : {glm::vec2(0, 0), glm::vec2(1, 0), glm::vec2(1, 1), glm::vec2(0, 1)}) {
        const glm::vec2 position = glm::mix(square.low, square.high, corner);
        const glm::vec2 uv = corner * square.textureRepeats;
        obj << "v " << position.x << ' ' << position.y << ' ' << square.z << "\nvt " << uv.x << ' ' << uv.y << '\n';
    }
    obj << "f 1/1/1 2/2/1 3/3/1 4/4/1\n";
    const std::string map = square.texture.empty() ? "" : "map_Kd " + square.texture + "\n";
    files.write(square.name + ".mtl", "newmtl material\nKd 1 1 1\n" + map);
    return files.write(square.name + ".obj", obj.str());
}

void writeTexture(const TempDir& files, const std::string& name, const std::array<uint8_t, 3>& color) {
    Image image{64, 64, {}};
    for (int i = 0; i < 64 * 64; i++) image.rgb.insert(image.rgb.end(), color.begin(), color.end());
    writePng(files.file(name), image);
}

}  // namespace

// Without this, a missing validation layer would make every other test pass.
TEST_CASE("render: validation is on and its errors are counted") {
    TestRenderer renderer;
    renderer.expectedErrors = 1;
    const VkBufferCreateInfo noUsage{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 16};
    VkBuffer buffer = VK_NULL_HANDLE;
    MESSAGE("The next validation error is deliberate");
    if (vkCreateBuffer(renderer.engine->device, &noUsage, nullptr, &buffer) == VK_SUCCESS) {
        vkDestroyBuffer(renderer.engine->device, buffer, nullptr);
    }
}

TEST_CASE("render: an empty scene draws and follows the window size") {
    TestRenderer renderer;
    renderer.drawFrames(3);
    SDL_SetWindowSize(renderer.engine->window, 800, 600);
    renderer.engine->resizeRequested = true;
    renderer.drawFrames(3);

    int width = 0, height = 0;
    SDL_GetWindowSizeInPixels(renderer.engine->window, &width, &height);
    CHECK(renderer.engine->swapchainExtent.width == static_cast<uint32_t>(width));
    CHECK(renderer.engine->swapchainExtent.height == static_cast<uint32_t>(height));
}

TEST_CASE("render: a model loads, and reloading it replaces the old copy") {
    TestRenderer renderer;
    renderer.load();
    renderer.checkWholeModelIsDrawn();

    // Leave texture slots for one more copy, so a reload fails if the one before it did not give its slots back.
    const std::vector<int> slots = renderer.takeAllTextureSlots();
    for (int i = 0; i < kModelTextures; i++) renderer.engine->releaseGlobalTexture(slots.at(i));

    for (int i = 0; i < 3; i++) {
        const std::weak_ptr<LoadedScene> old = renderer.engine->loadedScenes.at(renderer.model);
        renderer.load();
        renderer.checkWholeModelIsDrawn();
        CHECK(old.expired());
    }
    CHECK(renderer.engine->loadedScenes.size() == 1);
}

TEST_CASE("render: every culling mode draws the whole model, with shadows and bloom on and off") {
    TestRenderer renderer;
    renderer.load();
    for (const CullMode mode : {CullMode::None, CullMode::Cpu, CullMode::Gpu}) {
        for (const bool effects : {true, false}) {
            CAPTURE(static_cast<int>(mode));
            CAPTURE(effects);
            renderer.engine->cullMode = mode;
            renderer.engine->shadows.enabled = effects;
            renderer.engine->post.bloom.enabled = effects;
            renderer.checkWholeModelIsDrawn();
        }
    }
}

TEST_CASE("render: culling never changes the picture") {
    TestRenderer renderer;
    VulkanEngine& engine = *renderer.engine;
    renderer.drawPictureFrames();
    const Image empty = renderer.capture();
    renderer.load(assetPath("OrientationTest.glb"));  // a box with arrows on its sides, all opaque

    // Circle the box while looking past its center, so parts are fully or partly hidden, and fully or partly outside
    // the view.
    constexpr int kStops = 16;
    int outsideView = 0;
    int occluded = 0;
    for (int stop = 0; stop < kStops; stop++) {
        CAPTURE(stop);
        const float angle = glm::two_pi<float>() * static_cast<float>(stop) / kStops;
        renderer.camera.position = {9.f * std::sin(angle), 2.f, 9.f * std::cos(angle)};
        renderer.camera.yaw = -angle + 0.4f;
        const std::string name = "culling-" + std::to_string(stop);

        engine.cullMode = CullMode::None;
        renderer.drawPictureFrames();
        const Image expected = renderer.capture();
        const int allSurfaces = engine.stats.drawcallCount;
        CHECK(expected != empty);

        engine.cullMode = CullMode::Cpu;
        renderer.drawPictureFrames();
        renderer.checkSamePicture(expected, name + "-cpu");
        const int insideView = engine.stats.drawcallCount;
        outsideView += allSurfaces - insideView;

        engine.cullMode = CullMode::Gpu;
        renderer.drawPictureFrames();
        renderer.checkSamePicture(expected, name + "-gpu");
        const int hidden = static_cast<int>(engine.stats.occludedSurfaces);
        CHECK(engine.stats.drawcallCount + hidden == insideView);
        occluded += hidden;
    }
    CHECK(outsideView > 0);
    CHECK(occluded > 0);
}

TEST_CASE("render: culling keeps blended surfaces") {
    TestRenderer renderer;
    renderer.load();
    renderer.engine->cullMode = CullMode::None;
    renderer.drawPictureFrames();
    const Image expected = renderer.capture();

    renderer.engine->cullMode = CullMode::Cpu;
    renderer.drawPictureFrames();
    renderer.checkSamePicture(expected, "blended-cpu");

    // Mesa's lavapipe applies the count of the last vkCmdDrawIndexedIndirectCount to a later vkCmdDrawIndexedIndirect,
    // so blended surfaces vanish when the late opaque pass draws nothing.
    if (renderer.usesCpuDriver()) return;
    renderer.engine->cullMode = CullMode::Gpu;
    renderer.drawPictureFrames();
    renderer.checkSamePicture(expected, "blended-gpu");
}

TEST_CASE("render: opaque, blended and cutout materials match the approved picture") {
    TestRenderer renderer;
    renderer.load();
    renderer.engine->cullMode = CullMode::Cpu;    // see "culling keeps blended surfaces"
    renderer.camera.position = {0.f, 1.f, 5.6f};  // the model fills the width
    renderer.drawPictureFrames();
    renderer.checkPicture("alpha-blend-modes");
}

TEST_CASE("render: materials without PBR textures get exact diffuse light") {
    const TempDir files;
    const std::string square = writeSquare(files, {});
    TestRenderer renderer;
    VulkanEngine& engine = *renderer.engine;
    renderer.load(square);
    engine.shadows.enabled = false;
    engine.post.bloom.enabled = false;
    engine.post.tonemapOperator = TONEMAP_REINHARD;
    engine.sceneData.sunlightColor = {1.f, 0.5f, 0.25f, 0.f};
    engine.sceneData.sunlightDirection = {0.f, -0.6f, -0.8f, 0.f};
    renderer.drawPictureFrames();

    // The sun is 0.8 as strong at this angle: light (0.8, 0.4, 0.2), then x / (x + 1), then sRGB. Ambient or specular
    // light would make it brighter.
    CHECK(shareOfColor(renderer.capture(), {178, 146, 113}) > 0.05);
}

TEST_CASE("render: view modes show exact material values") {
    TestRenderer renderer;
    renderer.load(assetPath("OrientationTest.glb"));  // its materials are plain factors, without textures
    struct Expected {
        int mode;
        std::array<int, 3> color;
    };
    // The box: base color (0.34, 0.68, 1), roughness 0.5, metalness 1, and a side that faces the camera (+Z).
    const Expected box[] = {
        {VIEW_MODE_BASE_COLOR, {158, 215, 255}},
        {VIEW_MODE_NORMAL, {128, 128, 255}},
        {VIEW_MODE_VERTEX_NORMAL, {128, 128, 255}},
        {VIEW_MODE_ROUGHNESS, {128, 128, 128}},
        {VIEW_MODE_METALNESS, {255, 255, 255}},
        {VIEW_MODE_OCCLUSION, {255, 255, 255}},
        {VIEW_MODE_EMISSIVE, {0, 0, 0}},
    };
    for (const Expected& expected : box) {
        CAPTURE(expected.mode);
        renderer.engine->sceneData.viewMode = expected.mode;
        renderer.drawPictureFrames();
        CHECK(shareOfColor(renderer.capture(), expected.color) > 0.05);
    }
}

TEST_CASE("render: the depth view darkens with distance") {
    TestRenderer renderer;
    renderer.load(assetPath("OrientationTest.glb"));
    renderer.engine->sceneData.viewMode = VIEW_MODE_DEPTH;
    const auto brightest = [&](float distance) {
        renderer.camera.position.z = distance;
        renderer.drawPictureFrames();
        return static_cast<int>(std::ranges::max(renderer.capture().rgb));
    };
    const int closeUp = brightest(7.f);
    const int distant = brightest(14.f);
    CHECK(closeUp < 255);
    CHECK(distant < closeUp);
}

TEST_CASE("render: wireframe draws only lines, the same in every culling mode") {
    TestRenderer renderer;
    VulkanEngine& engine = *renderer.engine;
    if (!engine.wireframeSupported) {
        MESSAGE("Skipped: this GPU cannot draw triangles as lines");
        return;
    }
    engine.sceneData.viewMode = VIEW_MODE_WIREFRAME;
    renderer.drawPictureFrames();
    const Image empty = renderer.capture();
    renderer.load(assetPath("OrientationTest.glb"));

    engine.cullMode = CullMode::None;
    engine.sceneData.viewMode = VIEW_MODE_BASE_COLOR;
    renderer.drawPictureFrames();
    const double solidShare = differingPixels(renderer.capture(), empty, kTolerance);
    engine.sceneData.viewMode = VIEW_MODE_WIREFRAME;
    renderer.drawPictureFrames();
    const Image lines = renderer.capture();
    const double lineShare = differingPixels(lines, empty, kTolerance);
    CHECK(lineShare > 0.001);
    CHECK(lineShare < solidShare / 2.0);
    CHECK(shareOfColor(lines, {217, 217, 217}) == doctest::Approx(lineShare));

    for (const CullMode mode : {CullMode::Cpu, CullMode::Gpu}) {
        engine.cullMode = mode;
        renderer.drawPictureFrames();
        renderer.checkSamePicture(lines, "wireframe-cull-" + std::to_string(static_cast<int>(mode)));
    }
}

TEST_CASE("render: the shadow cascade view shows the cascade and its shadows") {
    const TempDir files;
    TestRenderer renderer;
    VulkanEngine& engine = *renderer.engine;
    renderer.load(writeSquare(files, {}));
    renderer.load(writeSquare(files, {.name = "blocker", .low = {-0.5f, 2.f}, .high = {0.5f, 3.f}, .z = 1.f}));
    engine.sceneData.sunlightDirection = {0.f, -0.6f, -0.8f, 0.f};
    engine.sceneData.viewMode = VIEW_MODE_SHADOW_CASCADES;
    const auto draw = [&](float shadowDistance) {
        engine.shadows.distance = shadowDistance;
        renderer.drawPictureFrames();
        return renderer.capture();
    };

    // The square is 7 units away. Each distance puts it in another cascade, and the last one leaves it out.
    const Image nearest = draw(100.f);
    CHECK(shareOfColor(nearest, {255, 0, 0}) > 0.05);
    CHECK(shareOfColor(nearest, {51, 0, 0}) > 0.003);
    CHECK(shareOfColor(draw(40.f), {0, 255, 0}) > 0.05);
    CHECK(shareOfColor(draw(20.f), {0, 0, 255}) > 0.05);
    CHECK(shareOfColor(draw(5.f), {128, 128, 128}) > 0.05);

    engine.shadows.enabled = false;
    CHECK(shareOfColor(draw(100.f), {128, 128, 128}) > 0.05);
}

TEST_CASE("render: the texture density view compares texels with pixels") {
    const TempDir files;
    writeTexture(files, "color.png", {255, 255, 255});
    TestRenderer renderer;
    VulkanEngine& engine = *renderer.engine;
    engine.sceneData.viewMode = VIEW_MODE_TEXTURE_DENSITY;
    renderer.drawPictureFrames();
    const float pixelsPerUnit = std::abs(engine.sceneData.proj[1][1]) * kHeight / 2.f / renderer.camera.position.z;
    const float squarePixels = 4.f * pixelsPerUnit;

    const auto draw = [&](const Square& square) {
        renderer.load(writeSquare(files, square));
        renderer.drawPictureFrames();
        return renderer.capture();
    };
    const auto drawDensity = [&](float texelsPerPixel) {
        return draw({.textureRepeats = texelsPerPixel * squarePixels / 64.f, .texture = "color.png"});
    };
    CHECK(shareOfColor(drawDensity(0.25f), {0, 0, 255}) > 0.05);
    CHECK(shareOfColor(drawDensity(1.f), {0, 255, 0}) > 0.05);
    CHECK(shareOfColor(drawDensity(2.f), {128, 128, 0}) > 0.05);
    CHECK(shareOfColor(drawDensity(4.f), {255, 0, 0}) > 0.05);
    CHECK(shareOfColor(draw({}), {128, 128, 128}) > 0.05);
}

TEST_CASE("render: the lighting only view ignores base color") {
    const TempDir files;
    TestRenderer renderer;
    const auto draw = [&](const std::array<uint8_t, 3>& color, int mode) {
        writeTexture(files, "color.png", color);
        renderer.load(writeSquare(files, {.texture = "color.png"}));
        renderer.engine->sceneData.viewMode = mode;
        renderer.drawPictureFrames();
        return renderer.capture();
    };
    const std::array<uint8_t, 3> red{255, 0, 0};
    const std::array<uint8_t, 3> green{0, 255, 0};
    CHECK(draw(red, VIEW_MODE_LIT) != draw(green, VIEW_MODE_LIT));
    const Image expected = draw(red, VIEW_MODE_LIGHTING_ONLY);
    draw(green, VIEW_MODE_LIGHTING_ONLY);
    renderer.checkSamePicture(expected, "lighting-only");
}

TEST_CASE("render: post-processing changes only the views that show lighting") {
    TestRenderer renderer;
    renderer.load(assetPath("OrientationTest.glb"));
    const PostSettings defaults;
    const PostSettings strong{.exposure = 4.f,
                              .tonemapOperator = TONEMAP_REINHARD,
                              .bloom = {.enabled = true, .intensity = 1.f, .threshold = 0.f}};
    const auto draw = [&](int mode, const PostSettings& settings) {
        renderer.engine->sceneData.viewMode = mode;
        renderer.engine->post = settings;
        renderer.drawPictureFrames();
        return renderer.capture();
    };
    const Image lit = draw(VIEW_MODE_LIT, defaults);
    CHECK(draw(VIEW_MODE_LIT, strong) != lit);
    const Image lightingOnly = draw(VIEW_MODE_LIGHTING_ONLY, defaults);
    CHECK(lightingOnly != lit);
    CHECK(draw(VIEW_MODE_LIGHTING_ONLY, strong) != lightingOnly);
    for (int mode = VIEW_MODE_BASE_COLOR; mode <= VIEW_MODE_CLUSTER_LIGHTS; mode++) {
        const Image expected = draw(mode, defaults);
        CHECK(expected != lit);
        draw(mode, strong);
        renderer.checkSamePicture(expected, "view-mode-" + std::to_string(mode));
    }
    draw(VIEW_MODE_LIT, defaults);
    renderer.checkSamePicture(lit, "view-mode-back-to-lit");
}

// Textured, blended and cutout materials.
static void checkViewModePicture(int mode, const std::string& name) {
    TestRenderer renderer;
    renderer.load();
    renderer.engine->cullMode = CullMode::Cpu;    // see "culling keeps blended surfaces"
    renderer.camera.position = {0.f, 1.f, 5.6f};  // the model fills the width
    renderer.engine->sceneData.viewMode = mode;
    renderer.drawPictureFrames();
    renderer.checkPicture(name);
}

TEST_CASE("render: the base color view matches the approved picture") {
    checkViewModePicture(VIEW_MODE_BASE_COLOR, "view-base-color");
}

TEST_CASE("render: the normal view matches the approved picture") {
    checkViewModePicture(VIEW_MODE_NORMAL, "view-normal");
}

TEST_CASE("render: the wireframe view matches the approved picture") {
    checkViewModePicture(VIEW_MODE_WIREFRAME, "view-wireframe");
}

TEST_CASE("render: the lighting only view matches the approved picture") {
    checkViewModePicture(VIEW_MODE_LIGHTING_ONLY, "view-lighting-only");
}

TEST_CASE("render: the texture density view matches the approved picture") {
    checkViewModePicture(VIEW_MODE_TEXTURE_DENSITY, "view-texture-density");
}

TEST_CASE("render: closing during a load is clean") {
    TestRenderer renderer;
    REQUIRE(renderer.engine->assetStreamer.requestLoad(renderer.model));
    renderer.drawFrames(2);
}

TEST_CASE("render: a load that needs more texture slots than are left fails and keeps the open scene") {
    TestRenderer renderer;
    renderer.load();
    const std::shared_ptr<LoadedScene> open = renderer.engine->loadedScenes.at(renderer.model);

    renderer.takeAllTextureSlots();
    renderer.load();
    CHECK(renderer.engine->loadedScenes.at(renderer.model) == open);
    renderer.checkWholeModelIsDrawn();
}

TEST_CASE("render: a load waits for released texture slots that the GPU still uses") {
    TestRenderer renderer;
    renderer.drawFrames(1);
    const std::vector<int> slots = renderer.takeAllTextureSlots();
    REQUIRE(renderer.engine->assetStreamer.requestLoad(renderer.model));
    // No frames run here, so the import is waiting for the next one when the slots are released.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    for (const int slot : slots) renderer.engine->releaseGlobalTexture(slot);

    renderer.drawFrames(1);
    CHECK(renderer.engine->assetStreamer.isLoading(renderer.model));
    renderer.finishLoading(renderer.model);
    renderer.checkWholeModelIsDrawn();
}
