// GpuCuller: GPU-driven frustum culling. Owns the culling compute pipeline and every per-frame-slot resource it
// writes (compacted opaque records, run counters, transparent work/commands, stats), and records the indirect draws
// that consume them. Persistent inputs come from GpuScene; binding numbers are CULL_BINDING_* in shaders/gpu_shared.h.

#pragma once

#include <vk_types.h>
#include <vk_descriptors.h>

#include <array>
#include <optional>
#include <vector>

#include "frame_overlap.h"
#include "gpu_scene.h"
#include "surface_binder.h"

class GpuProfiler;

// Counters of one finished cull dispatch, published once its slot's readback is safe.
struct GpuCullResult {
    uint32_t candidates;      // work items the dispatch covered
    uint32_t visibleSurfaces;
    uint32_t visibleTriangles;
};

class GpuCuller {
public:
    // Creates the pipeline, the descriptor layout, every slot's descriptor set (from `allocator`) and stats buffers.
    // sceneUniforms[slot] is that slot's GPUSceneData uniform buffer (frustum planes), bound at CULL_BINDING_SCENE.
    void init(VkDevice device, VmaAllocator allocator, DescriptorAllocator& descriptorAllocator,
        const std::array<VkBuffer, FRAME_OVERLAP>& sceneUniforms);

    // Recreates `slot`'s scene-sized buffers for `scene` and rewrites all nine descriptor bindings of its set.
    // Call after GpuScene::rebuild, once the slot's previous submission has finished (beginFrame waited).
    void resizeSlot(uint32_t slot, const GpuScene& scene);

    // Builds this frame's transparent work for `slot`: object ids far to near (squared distance from cameraPos to the
    // world-space origin) in the slot's host-written work buffer, plus the draw runs over that order. Opaque work is
    // persistent in GpuScene. Runs before vkCmdBeginRendering.
    void prepare(uint32_t slot, const GpuScene& scene, glm::vec3 cameraPos);

    // Clears the counters, dispatches the culling shader over the opaque and transparent work items, makes its writes
    // visible to the indirect draws, and copies the counters to the host-readable buffer. Needs prepare() first and a
    // non-empty scene. Records outside vkCmdBeginRendering.
    void record(VkCommandBuffer cmd, uint32_t slot, const GpuScene& scene, GpuProfiler& profiler);

    // Indirect draws of the opaque runs over their compacted ranges. Returns the vkCmdDraw* calls recorded.
    uint32_t drawOpaque(VkCommandBuffer cmd, uint32_t slot, const GpuScene& scene, SurfaceBinder& binder) const;
    // Indirect draws of this frame's transparent runs: consecutive surfaces sharing pipeline and index buffer in far-to-near
    // order. Draws inside one multi-draw execute in order, so back-to-front order is preserved. Returns the calls recorded.
    uint32_t drawTransparent(VkCommandBuffer cmd, uint32_t slot, SurfaceBinder& binder) const;

    // Counters of `slot`'s previous dispatch, if one is pending. beginFrame already waited for that submission, so the
    // read does not stall; the result describes that earlier frame, not the one being recorded.
    std::optional<GpuCullResult> collect(uint32_t slot);
    // Drops pending counters of every slot (they belong to a mode that is no longer active).
    void discardPending();

    // Destroys the pipeline, layouts and all buffers. The GPU must be idle.
    void destroy(VkDevice device);

private:
    struct Frame {
        VkDescriptorSet set { VK_NULL_HANDLE };
        VkBuffer sceneUniform { VK_NULL_HANDLE };
        // Compacted visible records of the opaque runs (GPU-written, drawn with indirect count); one record per opaque object.
        AllocatedBuffer compacted;
        // One uint per opaque run: visible records the shader wrote. GPU-only; cleared with vkCmdFillBuffer before every dispatch.
        AllocatedBuffer runCounts;
        // Object ids of this frame's transparent objects, far to near. Host-written before submit; one uint per transparent object.
        AllocatedBuffer transparentWork;
        // One VkDrawIndexedIndirectCommand per transparent object, written by the cull shader (instanceCount 0/1).
        AllocatedBuffer transparentCommands;
        // GPUCullStats written by the culling shader. GPU-only; cleared with vkCmdFillBuffer before every dispatch.
        AllocatedBuffer stats;
        // Host-readable copy of `stats`, written by vkCmdCopyBuffer after the dispatch.
        AllocatedBuffer statsReadback;
        // Candidate count of the dispatch whose counters `stats` holds; 0 when nothing is pending readback.
        uint32_t pendingCandidates { 0 };
    };

    void writeDescriptor(const Frame& frame, const GpuScene& scene) const;

    VkDevice device_ { VK_NULL_HANDLE };
    VmaAllocator allocator_ { VK_NULL_HANDLE };
    VkDescriptorSetLayout descriptorLayout_ { VK_NULL_HANDLE };
    VkPipelineLayout pipelineLayout_ { VK_NULL_HANDLE };
    VkPipeline pipeline_ { VK_NULL_HANDLE };
    std::array<Frame, FRAME_OVERLAP> frames_;

    // This frame's transparent state, rebuilt by prepare(): sort keys and runs over the transparent command buffer.
    DistanceKeys transparentSortKeys_;
    std::vector<GpuDrawRun> transparentRuns_;
};
