#include "gpu_profiler.h"

void GpuProfiler::init(VkInstance instance, VkDevice device, VkPhysicalDevice gpu, uint32_t queueFamily,
                       uint32_t framesInFlight) {
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(gpu, &props);
    timestampPeriod = props.limits.timestampPeriod;

    uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &familyCount, families.data());
    validBits = queueFamily < familyCount ? families[queueFamily].timestampValidBits : 0;

    beginLabel = (PFN_vkCmdBeginDebugUtilsLabelEXT)vkGetInstanceProcAddr(instance, "vkCmdBeginDebugUtilsLabelEXT");
    endLabel = (PFN_vkCmdEndDebugUtilsLabelEXT)vkGetInstanceProcAddr(instance, "vkCmdEndDebugUtilsLabelEXT");

    timestampsSupported = validBits > 0 && timestampPeriod > 0.f;
    if (!timestampsSupported) return;

    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = framesInFlight * 2 * PassCount;
    VK_CHECK(vkCreateQueryPool(device, &info, nullptr, &queryPool));

    pendingResults.resize(framesInFlight);
}

void GpuProfiler::destroy(VkDevice device) {
    if (queryPool != VK_NULL_HANDLE) {
        vkDestroyQueryPool(device, queryPool, nullptr);
        queryPool = VK_NULL_HANDLE;
    }
}

uint32_t GpuProfiler::queryIndex(uint32_t frameSlot, GpuPass pass, bool isEnd) const {
    return frameSlot * 2 * PassCount + (uint32_t)pass * 2 + (isEnd ? 1 : 0);
}

void GpuProfiler::collect(VkDevice device, uint32_t frameSlot) {
    if (!timestampsSupported) return;
    auto& pending = pendingResults[frameSlot];
    if (!pending.frame) return;
    const bool hasCull = pending.cull;
    pending = {};

    // The optional cull pair is last, so unwritten queries never block frame results.
    const uint32_t queryCount = 2 * (hasCull ? PassCount : FramePassCount);
    uint64_t data[2 * PassCount];
    VkResult result =
        vkGetQueryPoolResults(device, queryPool, frameSlot * 2 * PassCount, queryCount, queryCount * sizeof(uint64_t),
                              data, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
    if (result != VK_SUCCESS) return;

    const uint64_t mask = validBits < 64 ? (1ull << validBits) - 1 : UINT64_MAX;
    const float toMs = timestampPeriod / 1e6f;
    const auto elapsedMs = [&](uint64_t start, uint64_t end) {
        return static_cast<float>((end - start) & mask) * toMs;
    };
    for (uint32_t i = 0; i < FramePassCount; i++) {
        const float sample = elapsedMs(data[i * 2], data[i * 2 + 1]);
        smoothedMs[i] = hasSample ? smoothedMs[i] * 0.9f + sample * 0.1f : sample;
    }
    const float total = elapsedMs(data[0], data[2 * FramePassCount - 1]);
    smoothedTotal = hasSample ? smoothedTotal * 0.9f + total * 0.1f : total;
    if (hasCull) {
        const float sample = elapsedMs(data[2 * FramePassCount], data[2 * FramePassCount + 1]);
        cullMs = cullMs ? *cullMs * 0.9f + sample * 0.1f : sample;
    } else {
        cullMs.reset();
    }
    hasSample = true;
}

void GpuProfiler::reset(VkCommandBuffer cmd, uint32_t frameSlot) {
    if (!timestampsSupported) return;
    vkCmdResetQueryPool(cmd, queryPool, frameSlot * 2 * PassCount, 2 * PassCount);
    pendingResults[frameSlot] = {.frame = true};
}

void GpuProfiler::discardCullSamples() {
    for (auto& pending : pendingResults) pending.cull = false;
    cullMs.reset();
}

namespace {

VkPipelineStageFlags2 timestampStage(GpuPass pass) {
    return pass == GpuPass::CullDispatch ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                                         : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
}

}  // namespace

void GpuProfiler::begin(VkCommandBuffer cmd, uint32_t frameSlot, GpuPass pass) {
    if (beginLabel) {
        static const float colors[PassCount][4] = {
            {0.5f, 0.5f, 0.7f, 1.f}, {0.5f, 0.8f, 0.6f, 1.f}, {0.9f, 0.5f, 0.2f, 1.f}, {0.3f, 0.5f, 0.9f, 1.f},
            {0.9f, 0.6f, 0.3f, 1.f}, {0.9f, 0.4f, 0.5f, 1.f}, {0.4f, 0.8f, 0.4f, 1.f}, {0.8f, 0.4f, 0.8f, 1.f},
            {0.9f, 0.8f, 0.3f, 1.f}, {0.2f, 0.8f, 0.8f, 1.f},
        };
        VkDebugUtilsLabelEXT label{};
        label.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
        label.pLabelName = passName(pass);
        for (int i = 0; i < 4; i++) label.color[i] = colors[(uint32_t)pass][i];
        beginLabel(cmd, &label);
    }
    if (timestampsSupported) {
        vkCmdWriteTimestamp2(cmd, timestampStage(pass), queryPool, queryIndex(frameSlot, pass, false));
    }
}

void GpuProfiler::end(VkCommandBuffer cmd, uint32_t frameSlot, GpuPass pass) {
    if (timestampsSupported) {
        vkCmdWriteTimestamp2(cmd, timestampStage(pass), queryPool, queryIndex(frameSlot, pass, true));
        if (pass == GpuPass::CullDispatch) pendingResults[frameSlot].cull = true;
    }
    if (endLabel) {
        endLabel(cmd);
    }
}

float GpuProfiler::passMs(GpuPass pass) const {
    if (pass == GpuPass::CullDispatch) return cullMs.value_or(0.f);
    return smoothedMs[(uint32_t)pass];
}

float GpuProfiler::totalMs() const { return smoothedTotal; }

const char* GpuProfiler::passName(GpuPass pass) {
    switch (pass) {
        case GpuPass::Shadow:
            return "Shadow";
        case GpuPass::ClusterCull:
            return "Cluster cull";
        case GpuPass::Geometry:
            return "Geometry";
        case GpuPass::DepthPyramid:
            return "Depth pyramid";
        case GpuPass::LateGeometry:
            return "Late geometry";
        case GpuPass::Bloom:
            return "Bloom";
        case GpuPass::Tonemap:
            return "Tonemap";
        case GpuPass::Blit:
            return "Blit to swapchain";
        case GpuPass::Ui:
            return "ImGui";
        case GpuPass::CullDispatch:
            return "Early cull dispatch";
        default:
            return "Unknown";
    }
}
