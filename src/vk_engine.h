// VulkanEngine: owns the Vulkan device, swapchain, per-frame resources and the frame loop.

#pragma once

#include <vk_types.h>

#include <algorithm>
#include <array>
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
#include "gpu_profiler.h"
#include "upload_batch.h"
#include "editor_guides.h"
#include "gpu_scene.h"
#include "gpu_culler.h"
#include "asset_streamer.h"
#include <vk_deletion_queue.h>
#include <vk_descriptors.h>
#include <vk_pipelines.h>

struct ComputePushConstants {
	glm::vec4 data1;
	glm::vec4 data2;
	glm::vec4 data3;
	glm::vec4 data4;
};

// View > Culling. Gpu replaces CPU visibility and opaque sorting; transparent sorting stays on the CPU (GpuCuller::prepare).
enum class CullMode : uint8_t {
    None, // every candidate surface is drawn (unculled reference)
    Cpu,  // CPU frustum test per surface, one direct draw per visible surface
    Gpu,  // compute shader decides visibility; indirect (count) draws
};

struct ComputeEffect {
	const char* name;

	VkPipeline pipeline;
	VkPipelineLayout layout;

	ComputePushConstants data;
};

struct FrameData {
	VkSemaphore swapchainSemaphore;
	uint64_t frameTimelineValue {0};
    AllocatedBuffer sceneDataBuffer;
    AllocatedBuffer lightBuffer;
    VkDescriptorSet globalDescriptor;

    VkCommandPool commandPool;
    VkCommandBuffer mainCommandBuffer;
};

constexpr uint32_t MAX_GLOBAL_TEXTURES = 4096;


// Fixed-size window of the most recent samples; mean and max are over the stored samples only.
struct RollingStat {
    static constexpr size_t windowSize = 256;

    void reset() { count = 0; next = 0; sum = 0.0; }
    void push(float value)
    {
        if (count == windowSize) sum -= samples[next];
        samples[next] = value;
        sum += value;
        next = (next + 1) % windowSize;
        if (count < windowSize) count++;
    }
    uint32_t sampleCount() const { return static_cast<uint32_t>(count); }
    float mean() const
    {
        return count == 0 ? 0.f : static_cast<float>(sum / count);
    }
    float max() const
    {
        float m = 0.f;
        for (size_t i = 0; i < count; i++) m = std::max(m, samples[i]);
        return m;
    }

private:
    std::array<float, windowSize> samples {};
    size_t count { 0 };
    size_t next { 0 };
    double sum { 0.0 };
};

// Imported lights are scaled per kind: file intensities differ by orders of magnitude between directional lights
// (irradiance), point/spot lights (intensity at 1 m, scaled by the file's units squared) and emissive-surface lights.
struct LightingSettings {
    bool sunEnabled { true };         // the editor sun (sunlight color/direction); off leaves only scene lights
    bool emissiveLights { true };     // point lights generated from emissive surfaces at import
    float directionalScale { 0.005f };
    float punctualScale { 0.00001f }; // point and spot
    float emissiveScale { 25.f };     // emissive radiance is limited to ~1; real lamps are not
};

struct ShadowSettings {
    bool enabled { true };            // cascaded sun shadows
    float distance { 4000.f };        // world units from the camera that the cascades cover
    float normalBiasTexels { 1.5f };  // receiver offset along the normal
    float depthBiasTexels { 1.5f };   // constant depth bias along the light direction
};

struct PostSettings {
    float exposure { 1.f };           // linear multiplier applied before tone mapping
    uint32_t tonemapOperator { TONEMAP_ACES }; // TONEMAP_*
    bool bloomEnabled { true };
    float bloomIntensity { 0.1f };    // bloom added to the HDR color before tone mapping
    float bloomThreshold { 1.0f };    // scene-linear brightness above which pixels glow
    bool bloomActive() const { return bloomEnabled && bloomIntensity > 0.f; }
};

// The scene lights uploaded to the GPU this frame, in shader index order. Built once per frame by gatherLights(), so
// the upload and the shadow caster's index can never disagree.
struct UploadedLights {
    std::vector<GPULight> lights;     // at most MAX_SCENE_LIGHTS
    int firstDirectional { -1 };      // index into `lights`, -1 when there is none
};

struct EngineStats {
    float frametime;
    int triangleCount;
    int drawcallCount;
    float geometryRecordTime;
    // Rolling mean/max of geometryRecordTime over the last RollingStat::windowSize frames in the current mode.
    float geometryRecordTimeAvg { 0.f };
    float geometryRecordTimeMax { 0.f };
    // vkCmdDraw* calls recorded this frame (distinct from drawcallCount, which counts visible surfaces).
    uint32_t apiDrawCalls { 0 };
    uint32_t geometryRecordSamples { 0 };
    uint32_t candidateSurfaces { 0 };
    uint32_t culledSurfaces { 0 };
    uint32_t enabledLights { 0 };     // enabled scene lights last frame, before the MAX_SCENE_LIGHTS cap
};

class VulkanEngine;

// Opaque and transparent mesh pipelines shared by glTF and Assimp scenes.
struct MeshPipelines {
    MaterialPipeline opaquePipeline;
    MaterialPipeline transparentPipeline;


    void buildPipelines(VulkanEngine* engine);
    void clearResources(VkDevice device);

};

class VulkanEngine {
public:
    int frameNumber { 0 };

    VkExtent2D windowExtent { 1280, 720 };

    struct SDL_Window* window { nullptr };

    VkInstance instance;
    VkDebugUtilsMessengerEXT debug_messenger;
    VkPhysicalDevice chosenGPU;
    VkDevice device;
    float maxSamplerAnisotropy { 0.f };

    VkQueue graphicsQueue;
    uint32_t graphicsQueueFamily;

    VkDescriptorPool imguiPool {VK_NULL_HANDLE};

    FrameData frames[FRAME_OVERLAP];

    VkSurfaceKHR surface;
    VkSwapchainKHR swapchain;
    VkFormat swapchainImageFormat;
	VkExtent2D swapchainExtent;
	VkExtent2D drawExtent;


    DescriptorAllocator globalDescriptorAllocator;

    VkPipelineLayout gradientPipelineLayout;
    
    std::vector<VkImage> swapchainImages;
    std::vector<VkImageView> swapchainImageViews;
    std::vector<VkSemaphore> swapchainRenderSemaphores;
    std::vector<bool> swapchainImageInitialized;
    std::vector<VkFence> swapchainPresentFences;
    std::vector<bool> swapchainPresentPending;

	VkDescriptorSet drawImageDescriptors = VK_NULL_HANDLE;
	VkDescriptorSetLayout drawImageDescriptorLayout;
    uint32_t globalTextureCount{ 0 };
    std::map<std::pair<VkImageView, VkSampler>, int> globalTextureSlots;
    int addGlobalTexture(VkImageView view, VkSampler sampler);
    // Takes a fresh slot (no dedup) bound to `placeholder` in every frame set; retargetGlobalTexture swaps it later.
    int reserveGlobalTexture(VkImageView placeholder, VkSampler sampler);
    // Call only while recording the current frame. Rewrites this frame's set now and the others when their frame begins.
    void retargetGlobalTexture(int slot, VkImageView view, VkSampler sampler);
    void forgetGlobalTexture(VkImageView view);
    void forgetGlobalSampler(VkSampler sampler);


    VmaAllocator allocator; // vma lib allocator

	VkDescriptorSetLayout gpuSceneDataDescriptorLayout;

    MeshPipelines meshPipelines;
    EditorGuides editorGuides;
    CullMode cullMode { CullMode::Gpu };
    // Rolling window of total CPU geometry recording time (visibility work + draws) for the active culling mode.
    // Cleared when the mode changes so a window never mixes modes.
    RollingStat geometryRecordWindow;
    CullMode geometryRecordMode { CullMode::Gpu };

    // draw resources
    AllocatedImage drawImage;
    AllocatedImage depthImage;

	AllocatedImage postProcessingImage;
	VkPipeline postProcessPipeline {VK_NULL_HANDLE};
	VkPipelineLayout postProcessPipelineLayout {VK_NULL_HANDLE};
	VkDescriptorSetLayout postProcessImageLayout {VK_NULL_HANDLE};

	VkSemaphore timelineSemaphore {VK_NULL_HANDLE};
	uint64_t timelineValue {0};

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
	
    GPUSceneData sceneData;
    LightingSettings lighting;
    ShadowSettings shadows;
    PostSettings post;

    EngineStats stats;
    GpuProfiler gpuProfiler;

	std::vector<ComputeEffect> backgroundEffects;
	int currentBackgroundEffect{ 0 };

    // initializes everything in the engine
    void init();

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
    VkPresentModeKHR presentMode { VK_PRESENT_MODE_FIFO_KHR };
    bool freezeRendering{false};
private:
    struct PendingTextureWrite {
        int slot;
        VkImageView view;
        VkSampler sampler;
    };
    std::array<std::vector<PendingTextureWrite>, FRAME_OVERLAP> pendingTextureWrites;
    void writeGlobalTexture(VkDescriptorSet set, int slot, VkImageView view, VkSampler sampler);
    void applyPendingTextureWrites(uint32_t slot);

    uint64_t gpuSceneVersion { 0 }; // sceneStructureVersion the GPU scene was built for
    std::array<uint64_t, FRAME_OVERLAP> slotSceneVersion {}; // gpuSceneVersion each slot's descriptors were written for
    // Bumped whenever a scene is loaded or replaced; draw() rebuilds the GPU scene on a mismatch.
    // Starts at 1 so the first frame builds it (gpuSceneVersion starts at 0).
    uint64_t sceneStructureVersion { 1 };

    // Persistent object table and buffers, shared by the CPU and GPU draw paths.
    GpuScene gpuScene;
    // Culling pipeline and per-slot cull resources (Gpu mode only).
    GpuCuller gpuCuller;

    CpuDrawList cpuDrawList;
    std::array<AllocatedImage, SHADOW_CASCADE_COUNT> shadowMaps;
    VkPipeline shadowPipeline { VK_NULL_HANDLE };
    VkPipelineLayout shadowPipelineLayout { VK_NULL_HANDLE };
    std::array<glm::mat4, SHADOW_CASCADE_COUNT> shadowViewProj {};
    bool shadowPassActive { false }; // this frame renders sun shadows
    UploadedLights uploadedLights;

    static constexpr uint32_t kBloomMaxMips = 6;
    AllocatedImage bloomImage;                                // half resolution, kBloomMaxMips mips
    std::array<VkImageView, kBloomMaxMips> bloomViews {};     // one single-mip view per level
    uint32_t bloomMipCount { 0 };
    VkSampler bloomSampler { VK_NULL_HANDLE };
    VkPipeline bloomPipeline { VK_NULL_HANDLE };
    VkPipelineLayout bloomPipelineLayout { VK_NULL_HANDLE };
    VkDescriptorSetLayout bloomDescriptorLayout { VK_NULL_HANDLE };

    // Rebuilds the GpuScene and records its upload; frames in flight keep the old buffers and each slot rebinds on its turn.
    void rebuildGpuScene(VkCommandBuffer cmd);
    // Rebinds `slot`'s object and cull descriptors to the current GpuScene buffers if they are stale. The slot must be idle.
    void syncGpuSceneSlot(uint32_t slot);
    // Collects last stats, prepares and records the cull dispatch for the current slot; returns the CPU time spent.
    std::chrono::steady_clock::duration recordGpuCulling(VkCommandBuffer cmd);
    void writeSceneData();
    void drawGeometryGpuCulled(VkCommandBuffer cmd);

    void updateScene(const glm::mat4& viewMatrix);
    // Builds this frame's uploaded light list, and from it the shadow caster and light count; call before updateShadowCascades.
    void gatherLights();
    bool beginFrame(uint32_t& swapchainImageIndex);
    VkCommandBuffer beginCommandBuffer();
    void recordBackgroundPass(VkCommandBuffer cmd);
    void recordGeometryPass(VkCommandBuffer cmd);
    void recordTonemapPass(VkCommandBuffer cmd);
    void recordBlitPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex);
    void recordUiPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex);
    void submitAndPresent(VkCommandBuffer cmd, uint32_t swapchainImageIndex);

    void initVulkan();

    void initSwapchain();

    bool createSwapchain();

    void destroySwapchain();

    void createRenderTargets(VkExtent2D extent);
    void writeDrawImageDescriptor();

    void initCommands();

    void initPipelines();
    void initBackgroundPipelines();
	void initPostProcessPipeline();
    void initShadowResources();
    void initBloomPipeline();
    void createBloomTargets(VkExtent2D extent);
    void destroyBloomTargets();
    void recordBloomPass(VkCommandBuffer cmd);
    void updateShadowCascades();
    void recordShadowPass(VkCommandBuffer cmd);

    void initDescriptors();

    void initSyncStructures();


    void initImGui();

    void initDefaultData();
};
