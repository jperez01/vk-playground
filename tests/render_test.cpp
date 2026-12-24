// Runs the renderer in a hidden window with Vulkan validation on. Every test fails on any validation error, including
// errors from shutdown.
#include <doctest.h>

#include <chrono>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <SDL.h>
#include <imgui.h>

#include <vk_engine.h>

namespace {

// Opaque, blended and alpha-tested materials.
std::string modelPath() {
    return std::filesystem::absolute(TEST_ASSETS "/AlphaBlendModeTest.glb").lexically_normal().string();
}
constexpr int kModelTextures = 4;
constexpr int kModelSurfaces = 9;
constexpr int kModelTriangles = 61;

class TestRenderer {
public:
    TestRenderer() : engine(std::make_unique<VulkanEngine>()) {
        engine->init({.validation = true, .showWindow = false});
        ImGui::GetIO().IniFilename = nullptr;  // do not read or write the user's layout
        camera.position = {0.f, 1.f, 7.f};     // sees the whole model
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

    void finishLoading() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(1);
        while (engine->assetStreamer.isLoading(model)) {
            if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("The model did not load in time");
            drawFrames(1);
        }
    }

    void load() {
        REQUIRE(engine->assetStreamer.requestLoad(model));
        finishLoading();
    }

    // GPU culling reports its counts a few frames late.
    void checkWholeModelIsDrawn() {
        drawFrames(5);
        CHECK(engine->stats.drawcallCount == kModelSurfaces);
        CHECK(engine->stats.triangleCount == kModelTriangles);
    }

    std::vector<int> takeAllTextureSlots() {
        std::vector<int> slots;
        while (const auto slot = engine->textureSlots.reserve(engine->completedTimelineValue())) slots.push_back(*slot);
        return slots;
    }

    const std::string model = modelPath();
    std::unique_ptr<VulkanEngine> engine;
    Camera camera;
    uint32_t expectedErrors{0};
};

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
    renderer.finishLoading();
    renderer.checkWholeModelIsDrawn();
}
