// VulkanEngine: owns the Vulkan device, swapchain, per-frame resources and the frame loop.

#pragma once

#include <vk_types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <utility>
#include <string>
#include <unordered_map>
#include <vector>
#include <chrono>

#include <vk_mem_alloc.h>

#include <camera.h>
#include "cpu_draw_list.h"
#include "scene.h"
#include "scene_import.h"
#include "surface_binder.h"
#include "gpu_profiler.h"
#include "upload_batch.h"
#include "editor_guides.h"
#include "gpu_scene.h"
#include "gpu_culler.h"
#include "asset_streamer.h"
#include "shadow_pass.h"
#include "bloom_pass.h"
#include "depth_pyramid_pass.h"
#include "cluster_cull_pass.h"
#include <texture_slot_pool.h>
#include <vk_deletion_queue.h>
#include <vk_descriptors.h>
#include <vk_pipelines.h>

// View > Culling. Gpu replaces CPU visibility and opaque sorting; transparent sorting stays on the CPU
// (GpuCuller::prepare).
enum class CullMode : uint8_t {
    None,  // every candidate surface is drawn (unculled reference)
    Cpu,   // CPU frustum test per surface, one direct draw per visible surface
    Gpu,   // compute shader decides visibility; indirect (count) draws
};

struct FrameData {
    VkSemaphore swapchainSemaphore;
    uint64_t frameTimelineValue{0};
    AllocatedBuffer sceneDataBuffer;
    AllocatedBuffer lightBuffer;
    AllocatedBuffer clusterBuffer;
    VkDescriptorSet globalDescriptor;

    VkCommandPool commandPool;
    VkCommandBuffer mainCommandBuffer;
};

constexpr uint32_t MAX_GLOBAL_TEXTURES = 4096;

// Fixed-size window of the most recent samples; mean and max are over the stored samples only.
struct RollingStat {
    static constexpr size_t windowSize = 256;

    void reset() {
        count = 0;
        next = 0;
        sum = 0.0;
    }
    void push(float value) {
        if (count == windowSize) sum -= samples[next];
        samples[next] = value;
        sum += value;
        next = (next + 1) % windowSize;
        if (count < windowSize) count++;
    }
    uint32_t sampleCount() const { return static_cast<uint32_t>(count); }
    float mean() const { return count == 0 ? 0.f : static_cast<float>(sum / count); }
    float max() const {
        float m = 0.f;
        for (size_t i = 0; i < count; i++) m = std::max(m, samples[i]);
        return m;
    }

private:
    std::array<float, windowSize> samples{};
    size_t count{0};
    size_t next{0};
    double sum{0.0};
};

// Imported lights are scaled per kind: file intensities differ by orders of magnitude between directional lights
// (irradiance), point/spot lights (intensity at 1 m, scaled by the file's units squared) and emissive-surface lights.
struct LightingSettings {
    bool sunEnabled{true};      // the editor sun (sunlight color/direction); off leaves only scene lights
    bool emissiveLights{true};  // point lights generated from emissive surfaces at import
    float directionalScale{0.005f};
    float punctualScale{0.00001f};  // point and spot
    float emissiveScale{25.f};      // emissive radiance is limited to ~1; real lamps are not
};

struct PostSettings {
    float exposure{1.f};                     // linear multiplier applied before tone mapping
    uint32_t tonemapOperator{TONEMAP_ACES};  // TONEMAP_*
    BloomSettings bloom;
};

// The other view modes show exact values.
inline bool usesPostProcessing(int viewMode) {
    return viewMode == VIEW_MODE_LIT || viewMode == VIEW_MODE_LIGHTING_ONLY;
}

// The scene lights uploaded to the GPU this frame, in shader index order. Built once per frame by gatherLights(), so
// the upload and the shadow caster's index can never disagree.
struct UploadedLights {
    std::vector<GPULight> lights;  // at most MAX_SCENE_LIGHTS
    int firstDirectional{-1};      // index into `lights`, -1 when there is none
};

struct EngineStats {
    float frametime;
    int triangleCount;
    int drawcallCount;
    float geometryRecordTime;
    // Rolling mean/max of geometryRecordTime over the last RollingStat::windowSize frames in the current mode.
    float geometryRecordTimeAvg{0.f};
    float geometryRecordTimeMax{0.f};
    // vkCmdDraw* calls recorded this frame (distinct from drawcallCount, which counts visible surfaces).
    uint32_t apiDrawCalls{0};
    uint32_t geometryRecordSamples{0};
    uint32_t candidateSurfaces{0};
    uint32_t culledSurfaces{0};
    uint32_t lateSurfaces{0};      // GPU culling: opaque surfaces only the late pass drew
    uint32_t occludedSurfaces{0};  // GPU culling: surfaces in the frustum hidden by the depth pyramid
    uint32_t enabledLights{0};     // enabled scene lights last frame, before the MAX_SCENE_LIGHTS cap
};

class VulkanEngine;

// The mesh pipeline variants. Opaque and blended differ in blending; the two-sided ones share their VkPipeline and only
// differ in the cull mode set at draw time.
struct MeshPipelines {
    MaterialPipeline opaque;
    MaterialPipeline opaqueTwoSided;
    MaterialPipeline blended;
    MaterialPipeline blendedTwoSided;
    // Draws any material as lines, with the same layout. Null when the GPU cannot draw triangles as lines.
    VkPipeline wireframe{VK_NULL_HANDLE};

    MaterialPipeline* select(bool blend, bool twoSided) {
        if (blend) return twoSided ? &blendedTwoSided : &blended;
        return twoSided ? &opaqueTwoSided : &opaque;
    }

    void buildPipelines(VulkanEngine* engine);
    void clearResources(VkDevice device);
};

struct EngineOptions {
#ifdef NDEBUG
    bool validation{false};
#else
    bool validation{true};
#endif
    bool showWindow{true};
};

class VulkanEngine {
public:
    int frameNumber{0};
    std::atomic<uint32_t> validationErrors{0};  // reported so far, through cleanup()

    VkExtent2D windowExtent{1280, 720};

    struct SDL_Window* window{nullptr};

    VkInstance instance;
    VkDebugUtilsMessengerEXT debug_messenger;
    VkPhysicalDevice chosenGPU;
    VkDevice device;
    float maxSamplerAnisotropy{0.f};
    bool wireframeSupported{false};

    VkQueue graphicsQueue;
    uint32_t graphicsQueueFamily;

    VkDescriptorPool imguiPool{VK_NULL_HANDLE};

    FrameData frames[FRAME_OVERLAP];

    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swapchainImageFormat;
    VkExtent2D swapchainExtent;
    VkExtent2D drawExtent;

    DescriptorAllocator globalDescriptorAllocator;

    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainImageViews;
    std::vector<VkSemaphore> swapchainRenderSemaphores;
    std::vector<bool> swapchainImageInitialized;
    std::vector<VkFence> swapchainPresentFences;
    std::vector<bool> swapchainPresentPending;

    TextureSlotPool textureSlots{MAX_GLOBAL_TEXTURES};
    std::map<std::pair<VkImageView, VkSampler>, int> globalTextureSlots;  // slots shared through addGlobalTexture
    int addGlobalTexture(VkImageView view, VkSampler sampler);
    // Takes an unused slot (no dedup) bound to `placeholder` in every frame set; retargetGlobalTexture swaps it later.
    int reserveGlobalTexture(VkImageView placeholder, VkSampler sampler);
    // Call only while recording the current frame. Rewrites this frame's set now and the others when their frame
    // begins.
    void retargetGlobalTexture(int slot, VkImageView view, VkSampler sampler);
    // Returns a reserved slot for reuse once the GPU has finished with it.
    void releaseGlobalTexture(int slot);

    VmaAllocator allocator;  // vma lib allocator

    VkDescriptorSetLayout gpuSceneDataDescriptorLayout;

    MeshPipelines meshPipelines;
    EditorGuides editorGuides;
    CullMode cullMode{CullMode::Gpu};
    bool occlusionCulling{true};  // GPU culling: test the late pass against the depth pyramid
    // Rolling window of total CPU geometry recording time (visibility work + draws) for the active culling mode.
    // Cleared when the mode changes so a window never mixes modes.
    RollingStat geometryRecordWindow;
    CullMode geometryRecordMode{CullMode::Gpu};
    std::chrono::steady_clock::duration geometryRecordElapsed{};  // this frame's CPU culling and draw recording so far

    // draw resources
    AllocatedImage drawImage;
    AllocatedImage depthImage;

    AllocatedImage postProcessingImage;
    VkPipeline postProcessPipeline{VK_NULL_HANDLE};
    VkPipelineLayout postProcessPipelineLayout{VK_NULL_HANDLE};
    VkDescriptorSetLayout postProcessImageLayout{VK_NULL_HANDLE};

    VkSemaphore timelineSemaphore{VK_NULL_HANDLE};
    uint64_t timelineValue{0};
    uint64_t completedTimelineValue() const;  // the last submit the GPU has finished

    DeletionQueue deletionQueue;

    UploadContext uploadContext;

    AllocatedImage whiteImage;
    AllocatedImage blackImage;
    AllocatedImage greyImage;
    AllocatedImage errorCheckerboardImage;
    AllocatedImage flatNormalImage;
    AllocatedImage neutralOrmImage;

    VkSampler defaultSamplerLinear;
    VkSampler defaultSamplerNearest;
    std::map<SamplerDesc, VkSampler> materialSamplers;  // those that differ from defaultSamplerLinear
    // Samplers live until cleanup: a file can ask for only a few hundred distinct ones.
    VkSampler materialSampler(const SamplerDesc& desc);

    GPUSceneData sceneData{};
    LightingSettings lighting;
    ShadowSettings shadows;
    PostSettings post;

    EngineStats stats;
    GpuProfiler gpuProfiler;

    // initializes everything in the engine
    void init(const EngineOptions& options = {});

    // run rendering code
    void run(Camera& camera);

    // shuts down the engine
    void cleanup();

    // draw loop
    void draw();

    void drawGeometry(VkCommandBuffer cmd);

    void handleImGui(Camera& camera);
    bool resizeSwapchain();

    FrameData& getCurrentFrame();
    // Marks every object of `node` and its descendants for re-upload of world/normal matrices.
    // Call after changing the node's transform and refreshing the subtree's worldTransform.
    void markTransformsDirty(const Node& node);
    uint32_t getCurrentFrameSlot() const { return frameNumber % FRAME_OVERLAP; }

    PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSetKHR;

    std::unordered_map<std::string, std::shared_ptr<LoadedScene>> loadedScenes;
    void setScene(const std::string& key, std::shared_ptr<LoadedScene> scene);
    // The GPU scene when it matches the loaded scenes, otherwise nullptr (a rebuild is pending).
    const GpuScene* pickableScene() const { return gpuSceneVersion == sceneStructureVersion ? &gpuScene : nullptr; }

    AssetStreamer assetStreamer;

    float renderScale = 1;

    bool resizeRequested{false};
    VkPresentModeKHR presentMode{VK_PRESENT_MODE_FIFO_KHR};

private:
    struct PendingTextureWrite {
        int slot;
        VkImageView view;
        VkSampler sampler;
    };
    std::array<std::vector<PendingTextureWrite>, FRAME_OVERLAP> pendingTextureWrites;
    void writeGlobalTexture(VkDescriptorSet set, int slot, VkImageView view, VkSampler sampler);
    void applyPendingTextureWrites(uint32_t slot);

    uint64_t gpuSceneVersion{0};                             // sceneStructureVersion the GPU scene was built for
    std::array<uint64_t, FRAME_OVERLAP> slotSceneVersion{};  // gpuSceneVersion each slot's descriptors were written for
    // Bumped whenever a scene is loaded or replaced; draw() rebuilds the GPU scene on a mismatch.
    // Starts at 1 so the first frame builds it (gpuSceneVersion starts at 0).
    uint64_t sceneStructureVersion{1};

    // Persistent object table and buffers, shared by the CPU and GPU draw paths.
    GpuScene gpuScene;
    // Culling pipeline and per-slot cull resources (Gpu mode only).
    GpuCuller gpuCuller;

    CpuDrawList cpuDrawList;
    ShadowPass shadowPass;
    BloomPass bloomPass;
    DepthPyramidPass depthPyramidPass;
    ClusterCullPass clusterCullPass;
    UploadedLights uploadedLights;

    // Rebuilds the GpuScene and records its upload; frames in flight keep the old buffers and each slot rebinds on its
    // turn.
    void rebuildGpuScene(VkCommandBuffer cmd);
    // Rebinds `slot`'s object and cull descriptors to the current GpuScene buffers if they are stale. The slot must be
    // idle.
    void syncGpuSceneSlot(uint32_t slot);
    // Collects last stats, prepares and records the early cull for the current slot; returns the CPU time spent.
    std::chrono::steady_clock::duration recordGpuCulling(VkCommandBuffer cmd);
    // Host-writes this frame's scene uniforms and light buffer and records the dirty-object uploads. Must come after
    // updateScene and before any pass that reads them, and outside any rendering scope.
    void uploadSceneData(VkCommandBuffer cmd);
    // Binds the current frame's mesh state, with the wireframe pipeline in that view mode.
    SurfaceBinder surfaceBinder(VkCommandBuffer cmd);
    void drawGeometryGpuCulled(VkCommandBuffer cmd);
    void drawLateGeometryGpuCulled(VkCommandBuffer cmd);

    void updateScene(const glm::mat4& viewMatrix);
    // Builds this frame's uploaded light list, and from it the shadow caster and light count; call before
    // updateShadowCascades.
    void gatherLights();
    bool beginFrame(uint32_t& swapchainImageIndex);
    VkCommandBuffer beginCommandBuffer();
    // recordGeometryPass clears and draws (GPU culling: only what was visible last frame). After the depth pyramid,
    // recordLateGeometryPass culls again and draws the rest, then hands the draw image to compute.
    void recordGeometryPass(VkCommandBuffer cmd);
    void recordLateGeometryPass(VkCommandBuffer cmd);
    // `post`, or settings that leave the colors unchanged when a view mode shows exact values.
    PostSettings activePostSettings() const;
    void recordTonemapPass(VkCommandBuffer cmd);
    void recordBlitPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex);
    void recordUiPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex);
    void submitAndPresent(VkCommandBuffer cmd, uint32_t swapchainImageIndex);

    void initVulkan(bool validation);

    void initSwapchain();

    bool createSwapchain();

    void destroySwapchain();

    void createRenderTargets(VkExtent2D extent);

    void initCommands();

    void initPipelines();
    void initPostProcessPipeline();
    void initShadowResources();
    void updateShadowCascades();
    void recordShadowPass(VkCommandBuffer cmd);
    void recordClusterCullPass(VkCommandBuffer cmd);
    void recordBloomPass(VkCommandBuffer cmd);
    void recordDepthPyramidPass(VkCommandBuffer cmd);

    void initDescriptors();

    void initSyncStructures();

    void initImGui();

    void initDefaultData();
};
