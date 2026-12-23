#pragma once
#include <vk_types.h>
#include <array>
#include <optional>
#include <vector>

// Top-level passes are listed in recording order. CullDispatch is an optional subrange of Geometry, not a separate
// pass.
enum class GpuPass : uint32_t {
    Shadow,
    ClusterCull,
    Geometry,
    DepthPyramid,
    LateGeometry,
    Bloom,
    Tonemap,
    Blit,
    Ui,
    CullDispatch,
    Count
};

// Measures GPU time per pass with timestamp queries, one query range per frame in flight,
// and wraps each pass in a debug-utils label for frame captures.
class GpuProfiler {
public:
    void init(VkInstance instance, VkDevice device, VkPhysicalDevice gpu, uint32_t queueFamily,
              uint32_t framesInFlight);
    void destroy(VkDevice device);

    // Call after the CPU has waited for this frame slot's previous submit.
    void collect(VkDevice device, uint32_t frameSlot);
    // Call at the start of recording, outside any rendering scope.
    void reset(VkCommandBuffer cmd, uint32_t frameSlot);
    void begin(VkCommandBuffer cmd, uint32_t frameSlot, GpuPass pass);
    void end(VkCommandBuffer cmd, uint32_t frameSlot, GpuPass pass);
    void discardCullSamples();

    bool supported() const { return timestampsSupported; }
    float passMs(GpuPass pass) const;
    std::optional<float> cullDispatchMs() const { return cullMs; }
    float totalMs() const;
    static const char* passName(GpuPass pass);

private:
    static constexpr uint32_t PassCount = (uint32_t)GpuPass::Count;
    static constexpr uint32_t FramePassCount = (uint32_t)GpuPass::CullDispatch;

    struct PendingQueries {
        bool frame = false;
        bool cull = false;
    };

    uint32_t queryIndex(uint32_t frameSlot, GpuPass pass, bool isEnd) const;

    bool timestampsSupported{false};
    VkQueryPool queryPool{VK_NULL_HANDLE};
    float timestampPeriod{0.f};
    uint32_t validBits{0};

    std::vector<PendingQueries> pendingResults;
    std::array<float, FramePassCount> smoothedMs{};
    std::optional<float> cullMs;
    float smoothedTotal{0.f};
    bool hasSample{false};

    PFN_vkCmdBeginDebugUtilsLabelEXT beginLabel{nullptr};
    PFN_vkCmdEndDebugUtilsLabelEXT endLabel{nullptr};
};
