#include "gpu_culler.h"

#include "gpu_profiler.h"
#include "vk_images.h"
#include <vk_initializers.h>
#include <vk_pipelines.h>
#include <vk_resources.h>

#include <algorithm>

void GpuCuller::init(VkDevice device, VmaAllocator allocator, DescriptorAllocator& descriptorAllocator,
                     const std::array<VkBuffer, FRAME_OVERLAP>& sceneUniforms) {
    device_ = device;
    allocator_ = allocator;

    DescriptorLayoutBuilder builder;
    builder.addBinding(CULL_BINDING_CULL_DATA, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_OBJECTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_STATS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_COMPACTED, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_RUN_COUNTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_SCENE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
    builder.addBinding(CULL_BINDING_OPAQUE_WORK, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_TRANSPARENT_WORK, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_TRANSPARENT_CMDS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_VISIBILITY, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
    builder.addBinding(CULL_BINDING_DEPTH_PYRAMID, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    descriptorLayout_ = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT);

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUCullPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &descriptorLayout_;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout_));

    pipeline_ = vkutil::createComputePipeline(device, "frustum_cull.comp", pipelineLayout_);

    for (size_t slot = 0; slot < frames_.size(); slot++) {
        Frame& frame = frames_[slot];
        frame.set = descriptorAllocator.allocate(device, descriptorLayout_);
        frame.sceneUniform = sceneUniforms[slot];
        frame.stats = vkutil::createBuffer(
            allocator, sizeof(GPUCullStats),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        frame.statsReadback =
            vkutil::createBuffer(allocator, sizeof(GPUCullStats), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT);
    }
}

void GpuCuller::resizeSlot(uint32_t slot, const GpuScene& scene) {
    const uint32_t opaqueCount = scene.opaqueCount();
    const uint32_t transparentTotal = static_cast<uint32_t>(scene.transparentIds().size());
    Frame& frame = frames_[slot];
    // Compacted records: at most one per opaque object and phase. GPU-only.
    frame.compacted =
        vkutil::createBuffer(allocator_, sizeof(VkDrawIndexedIndirectCommand) * 2 * std::max<uint32_t>(opaqueCount, 1),
                             VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    // GPU-only: cleared with vkCmdFillBuffer and incremented by shader atomics, never touched by the host.
    frame.runCounts = vkutil::createBuffer(
        allocator_, sizeof(uint32_t) * 2 * std::max<size_t>(scene.opaqueRuns().size(), 1),
        VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    frame.transparentWork = vkutil::createBuffer(allocator_, sizeof(uint32_t) * std::max<uint32_t>(transparentTotal, 1),
                                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
    frame.transparentCommands =
        vkutil::createBuffer(allocator_, sizeof(VkDrawIndexedIndirectCommand) * std::max<uint32_t>(transparentTotal, 1),
                             VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    writeDescriptor(frame, scene);
}

// Writes the scene-dependent cull bindings of one slot; recordEarly writes the pyramid.
void GpuCuller::writeDescriptor(const Frame& frame, const GpuScene& scene) const {
    using vkutil::writeBuffer;
    constexpr VkDescriptorType ssbo = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    writeBuffer(device_, frame.set, CULL_BINDING_CULL_DATA, ssbo, scene.cullDataBuffer());
    writeBuffer(device_, frame.set, CULL_BINDING_OBJECTS, ssbo, scene.objectBuffer());
    writeBuffer(device_, frame.set, CULL_BINDING_STATS, ssbo, frame.stats.buffer);
    writeBuffer(device_, frame.set, CULL_BINDING_COMPACTED, ssbo, frame.compacted.buffer);
    writeBuffer(device_, frame.set, CULL_BINDING_RUN_COUNTS, ssbo, frame.runCounts.buffer);
    writeBuffer(device_, frame.set, CULL_BINDING_SCENE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, frame.sceneUniform,
                sizeof(GPUSceneData));
    writeBuffer(device_, frame.set, CULL_BINDING_OPAQUE_WORK, ssbo, scene.opaqueWorkBuffer());
    writeBuffer(device_, frame.set, CULL_BINDING_TRANSPARENT_WORK, ssbo, frame.transparentWork.buffer);
    writeBuffer(device_, frame.set, CULL_BINDING_TRANSPARENT_CMDS, ssbo, frame.transparentCommands.buffer);
    writeBuffer(device_, frame.set, CULL_BINDING_VISIBILITY, ssbo, scene.visibilityBuffer());
}

void GpuCuller::prepare(uint32_t slot, const GpuScene& scene, glm::vec3 cameraPos) {
    transparentRuns_.clear();
    sortFarToNear(scene.transparentIds(), scene.objects(), cameraPos, transparentSortKeys_);

    const uint32_t transparentTotal = static_cast<uint32_t>(transparentSortKeys_.size());
    if (transparentTotal > 0) {
        Frame& frame = frames_[slot];
        auto* work = static_cast<uint32_t*>(frame.transparentWork.info.pMappedData);
        for (uint32_t item = 0; item < transparentTotal; item++) {
            const uint32_t id = transparentSortKeys_[item].second;
            work[item] = id;
            appendToRun(transparentRuns_, scene.objects()[id], item);
        }
        VK_CHECK(
            vmaFlushAllocation(allocator_, frame.transparentWork.allocation, 0, sizeof(uint32_t) * transparentTotal));
    }
}

void GpuCuller::recordEarly(VkCommandBuffer cmd, uint32_t slot, const GpuScene& scene,
                            const DepthPyramidBinding& pyramid, GpuProfiler& profiler) {
    Frame& frame = frames_[slot];
    // The slot is idle and its set is not yet bound in this command buffer. The image changes on resize.
    const VkDescriptorImageInfo pyramidInfo{
        .sampler = VK_NULL_HANDLE, .imageView = pyramid.view, .imageLayout = pyramid.layout};
    VkWriteDescriptorSet pyramidWrite =
        vkinit::imageDescriptorWrite(CULL_BINDING_DEPTH_PYRAMID, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &pyramidInfo);
    pyramidWrite.dstSet = frame.set;
    vkUpdateDescriptorSets(device_, 1, &pyramidWrite, 0, nullptr);
    const uint32_t opaqueCount = scene.opaqueCount();
    const uint32_t transparentItems = static_cast<uint32_t>(transparentSortKeys_.size());
    const uint32_t workItems = opaqueCount + transparentItems;
    frame.pendingCandidates = workItems;

    // Counters live in device memory, so the shader's atomics never cross to host memory. Earlier uses of these
    // buffers belong to submissions beginFrame already waited for.
    vkCmdFillBuffer(cmd, frame.stats.buffer, 0, sizeof(GPUCullStats), 0);
    if (!scene.opaqueRuns().empty()) {
        vkCmdFillBuffer(cmd, frame.runCounts.buffer, 0, VK_WHOLE_SIZE, 0);
    }
    // The compute source covers the previous frame's late phase, which wrote the visibility read below.
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_CLEAR_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    push_ = {};
    push_.opaqueCount = opaqueCount;
    push_.transparentCount = transparentItems;
    push_.phase = CULL_PHASE_EARLY;
    push_.runCount = static_cast<uint32_t>(scene.opaqueRuns().size());
    push_.viewportExtent = {pyramid.viewport.width, pyramid.viewport.height};
    push_.mipCount = pyramid.mipCount;

    profiler.begin(cmd, slot, GpuPass::CullDispatch);
    dispatch(cmd, frame, opaqueCount);
    profiler.end(cmd, slot, GpuPass::CullDispatch);

    // Early commands and counts -> the early indirect draws.
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT, VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
}

void GpuCuller::dispatch(VkCommandBuffer cmd, const Frame& frame, uint32_t items) const {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelineLayout_, 0, 1, &frame.set, 0, nullptr);
    vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push_), &push_);
    vkCmdDispatch(cmd, (items + CULL_WORKGROUP_SIZE - 1) / CULL_WORKGROUP_SIZE, 1, 1);
}

void GpuCuller::recordLate(VkCommandBuffer cmd, uint32_t slot) {
    Frame& frame = frames_[slot];
    // Early cull counters and the pyramid writes -> the late phase's reads and atomics.
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT |
                              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    push_.phase = CULL_PHASE_LATE;
    // Rebinds: the pyramid pass may have bound its own compute pipeline and descriptors in between.
    dispatch(cmd, frame, push_.opaqueCount + push_.transparentCount);

    // Shader writes -> indirect command and count reads by the draws recorded afterwards, and -> the stats copy.
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);

    VkBufferCopy statsCopy{0, 0, sizeof(GPUCullStats)};
    vkCmdCopyBuffer(cmd, frame.stats.buffer, frame.statsReadback.buffer, 1, &statsCopy);
    // Copy -> host reads once the frame slot's timeline value has been waited on (collect).
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

uint32_t GpuCuller::drawOpaque(VkCommandBuffer cmd, uint32_t slot, const GpuScene& scene, SurfaceBinder& binder,
                               bool late) const {
    const Frame& frame = frames_[slot];
    constexpr uint32_t commandStride = sizeof(VkDrawIndexedIndirectCommand);
    const auto& runs = scene.opaqueRuns();
    const uint32_t commandBase = late ? scene.opaqueCount() : 0;
    const uint32_t countBase = late ? static_cast<uint32_t>(runs.size()) : 0;
    for (uint32_t runIndex = 0; runIndex < runs.size(); runIndex++) {
        const GpuDrawRun& run = runs[runIndex];
        binder.bind(run.pipeline, run.indexBuffer);
        vkCmdDrawIndexedIndirectCount(cmd, frame.compacted.buffer, commandStride * (commandBase + run.start),
                                      frame.runCounts.buffer, sizeof(uint32_t) * (countBase + runIndex), run.length,
                                      commandStride);
    }
    return static_cast<uint32_t>(runs.size());
}

uint32_t GpuCuller::drawTransparent(VkCommandBuffer cmd, uint32_t slot, SurfaceBinder& binder) const {
    const Frame& frame = frames_[slot];
    constexpr uint32_t commandStride = sizeof(VkDrawIndexedIndirectCommand);
    for (const GpuDrawRun& run : transparentRuns_) {
        binder.bind(run.pipeline, run.indexBuffer);
        vkCmdDrawIndexedIndirect(cmd, frame.transparentCommands.buffer, commandStride * run.start, run.length,
                                 commandStride);
    }
    return static_cast<uint32_t>(transparentRuns_.size());
}

std::optional<GpuCullResult> GpuCuller::collect(uint32_t slot) {
    Frame& frame = frames_[slot];
    if (frame.pendingCandidates == 0) return std::nullopt;

    VK_CHECK(vmaInvalidateAllocation(allocator_, frame.statsReadback.allocation, 0, sizeof(GPUCullStats)));
    const auto* gpuStats = static_cast<const GPUCullStats*>(frame.statsReadback.info.pMappedData);
    const GpuCullResult result{frame.pendingCandidates, gpuStats->visibleSurfaces, gpuStats->visibleTriangles,
                               gpuStats->lateSurfaces, gpuStats->occludedSurfaces};
    frame.pendingCandidates = 0;
    return result;
}

void GpuCuller::discardPending() {
    for (Frame& frame : frames_) frame.pendingCandidates = 0;
}

void GpuCuller::destroy(VkDevice device) {
    for (Frame& frame : frames_) {
        frame.compacted = {};
        frame.runCounts = {};
        frame.transparentWork = {};
        frame.transparentCommands = {};
        frame.stats = {};
        frame.statsReadback = {};
        frame.pendingCandidates = 0;
    }
    vkDestroyPipeline(device, pipeline_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    vkDestroyDescriptorSetLayout(device, descriptorLayout_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
    descriptorLayout_ = VK_NULL_HANDLE;
}
