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

#include <vk_mem_alloc.h>
 
#include <camera.h>
#include "scene.h"
#include "gpu_profiler.h"
#include "upload_batch.h"
#include "editor_guides.h"
#include <vk_deletion_queue.h>
#include <vk_descriptors.h>
#include <vk_pipelines.h>

struct ComputePushConstants {
	glm::vec4 data1;
	glm::vec4 data2;
	glm::vec4 data3;
	glm::vec4 data4;
};

// View > Culling. Gpu replaces the CPU visibility/sort path with prepareGpuCulling + drawGeometryGpuCulled.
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

// One drawable surface of a MeshNode in the persistent GPU scene. The object's id is its index in
// VulkanEngine::gpuObjects and its slot in the device-local object buffer; draws pass it as firstInstance.
// Surfaces of one MeshNode are contiguous (see NodeObjectRange). Rebuilt only when the scene structure changes.
struct GpuSceneObject {
    const Node* node;              // owning node; the scene keeps it alive until the next rebuild
    MaterialPipeline* pipeline;
    VkBuffer indexBuffer;
    uint32_t indexCount;
    uint32_t firstIndex;
    bool transparent;
    Bounds bounds;                 // local space
    VkDeviceAddress materialAddress;
    VkDeviceAddress vertexAddress;
    glm::mat4 world;               // cached node->worldTransform; refreshed when the object is dirty
};

struct NodeObjectRange {
    uint32_t first;
    uint32_t count;
};

// A maximal run of consecutive draw slots sharing pipeline and index buffer, submitted as one indirect call.
// Opaque runs are compacted by the culling shader (countIndex selects their visible-record counter);
// transparent runs keep their slots and are drawn in place so back-to-front order survives.
struct GpuDrawRun {
    MaterialPipeline* pipeline;
    VkBuffer indexBuffer;
    uint32_t start;            // first slot / record of the run
    uint32_t length;           // records in the run
    uint32_t countIndex;       // opaque runs: visible-record counter index; unused for transparent runs
};

struct FrameData {
	VkSemaphore swapchainSemaphore;
	uint64_t frameTimelineValue {0};
    AllocatedBuffer sceneDataBuffer;
    // Binds the cull pass's buffers for this slot (bindings listed in initDescriptors). Rewritten by rebuildGpuScene.
    VkDescriptorSet cullDescriptor { VK_NULL_HANDLE };
    // Compacted visible records of the opaque runs (GPU-written, drawn with indirect count); one record per opaque object.
    AllocatedBuffer compactedBuffer;
    // One uint per opaque run: visible records the shader wrote. GPU-only; cleared with vkCmdFillBuffer before every dispatch.
    AllocatedBuffer runCountBuffer;
    // Object ids of this frame's transparent objects, far to near. Host-written before submit; one uint per transparent object.
    AllocatedBuffer transparentWorkBuffer;
    // One VkDrawIndexedIndirectCommand per transparent object, written by the cull shader (instanceCount 0/1).
    AllocatedBuffer transparentCommandBuffer;
    // Host-visible source of this frame's dirty-object uploads into the persistent object buffer.
    // Safe to rewrite after beginFrame waits on frameTimelineValue; grows by doubling.
    AllocatedBuffer objectStaging;
    uint32_t objectStagingCapacity { 0 }; // in GPUObjectData entries
    // GPUCullStats written by the culling shader. GPU-only; cleared with vkCmdFillBuffer before every dispatch.
    AllocatedBuffer cullStatsBuffer;
    // Host-readable copy of cullStatsBuffer, written by vkCmdCopyBuffer after the dispatch.
    AllocatedBuffer cullStatsReadback;
    // Candidate count of the dispatch whose counters cullStatsBuffer holds; 0 when nothing is pending readback.
    uint32_t cullStatsCandidates { 0 };
    VkDescriptorSet globalDescriptor;

    VkCommandPool commandPool;
    VkCommandBuffer mainCommandBuffer;
};

constexpr unsigned int FRAME_OVERLAP = 2;
constexpr uint32_t MAX_GLOBAL_TEXTURES = 1000;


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
    void forgetGlobalTexture(VkImageView view);
    void forgetGlobalSampler(VkSampler sampler);


    VmaAllocator allocator; // vma lib allocator

	VkDescriptorSetLayout gpuSceneDataDescriptorLayout;
    VkDescriptorSetLayout cullDescriptorLayout { VK_NULL_HANDLE };
    VkPipelineLayout cullPipelineLayout { VK_NULL_HANDLE };
    VkPipeline cullPipeline { VK_NULL_HANDLE };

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

	VkSampler defaultSamplerLinear;
	VkSampler defaultSamplerNearest;
	
    // Persistent object table: one entry per (MeshNode, surface), indexed by object id.
    std::vector<GpuSceneObject> gpuObjects;
    // GPUObjectData per object (storage buffer, binding 2 of every globalDescriptor), device-local.
    // Sized exactly to gpuObjects (minimum one entry so the descriptor is always valid).
    AllocatedBuffer objectBuffer;
    // Persistent cull inputs, rebuilt with the table (device-local, minimum one element):
    // GPUCullData per object id, and GPUCullWorkItem per opaque object in draw order.
    AllocatedBuffer cullDataBuffer;
    AllocatedBuffer opaqueWorkBuffer;
    // Bumped whenever a scene is loaded or replaced; updateScene rebuilds the table on a mismatch.
    uint64_t sceneStructureVersion { 0 };
    GPUSceneData sceneData;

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

    float renderScale = 1;

    bool resizeRequested{false};
    VkPresentModeKHR presentMode { VK_PRESENT_MODE_FIFO_KHR };
    bool freezeRendering{false};
private:
    uint64_t gpuSceneVersion { 0 }; // sceneStructureVersion the table was built for
    std::unordered_map<const Node*, NodeObjectRange> nodeObjectRanges;
    std::vector<uint8_t> objectDirtyFlags; // per object id; dedupes dirtyObjects
    std::vector<uint32_t> dirtyObjects;
    // Object ids of this frame's draw lists. CPU path: opaque sorted by state, transparent far to near.
    // GPU path: only transparentDraws (far to near); opaque work is persistent.
    std::vector<uint32_t> opaqueDrawIndices;
    std::vector<std::pair<float, uint32_t>> transparentDraws;
    // Opaque runs over opaqueWorkBuffer order, computed by rebuildGpuScene.
    std::vector<GpuDrawRun> opaqueRuns;
    uint32_t opaqueCount { 0 };
    std::vector<uint32_t> transparentObjectIds; // transparent object ids in table order, for per-frame sorting
    // This frame's transparent runs over transparentCommandBuffer, rebuilt by prepareGpuCulling.
    std::vector<GpuDrawRun> transparentRuns;
    // Work items of the dispatch prepared this frame (opaque + transparent); 0 when nothing is dispatched.
    uint32_t gpuCullSlotCount { 0 };
    uint32_t prepareGpuCulling();
    void rebuildGpuScene();
    void flushDirtyObjects(VkCommandBuffer cmd);
    void sortOpaqueDrawIndices();
    void recordGpuCullDispatch(VkCommandBuffer cmd, uint32_t opaqueItems, uint32_t transparentItems);
    void writeSceneData();
    void drawGeometryGpuCulled(VkCommandBuffer cmd);
    void collectGpuCullStats();

    void updateScene(const glm::mat4& viewMatrix);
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
    void initCullPipeline();

    void initDescriptors();

    void initSyncStructures();


    void initImGui();

    void initDefaultData();
};
