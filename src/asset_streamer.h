// Streams imported scenes without blocking the main thread: workers import and decode, the main thread
// records a capped amount of GPU copies per frame and reveals geometry and textures as they arrive.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <retire_queue.h>
#include <vk_types.h>

#include "scene.h"
#include "scene_import.h"

namespace tf {
class Executor;
}
class VulkanEngine;

struct AssetLoadStatus {
    std::string fileName;
    bool importing;
    uint32_t texturesDone;
    uint32_t texturesTotal;
};

class AssetStreamer {
public:
    AssetStreamer();
    ~AssetStreamer();
    AssetStreamer(const AssetStreamer&) = delete;
    AssetStreamer& operator=(const AssetStreamer&) = delete;

    // All methods below run on the main thread.
    void init(VulkanEngine* engine);  // creates the worker pool
    void shutdown();                  // idempotent; waits for running workers
    // Queues an import of `key` (absolute normalized path). Returns false and logs "Already loading {}" if one is in
    // flight.
    bool requestLoad(const std::string& key);
    bool isLoading(const std::string& key) const;
    std::vector<AssetLoadStatus> status() const;
    void update();                                 // finishes imports, registers scenes
    void retire(uint64_t completedTimelineValue);  // frees staging the GPU has consumed
    void recordUploads(VkCommandBuffer cmd);       // records this frame's copies

private:
    // Main-thread-only state of one load. Workers see only the job id.
    struct LoadJob {
        std::string key;
        std::chrono::steady_clock::time_point started;
        bool importing{true};
        std::shared_ptr<LoadedScene> scene;
        std::vector<TextureRole> textureRoles;
        std::vector<std::vector<std::pair<int, VkSampler>>> textureSlots;  // reserved slots per texture
        uint32_t texturesTotal{0}, texturesDone{0};
        // geometry copy progress
        AllocatedBuffer geometryStaging;
        VkBuffer vertexDst{VK_NULL_HANDLE}, indexDst{VK_NULL_HANDLE};
        size_t vertexBytes{0}, indexBytes{0}, geometryCopied{0};
        bool geometryRecorded{false}, registered{false};
    };

    struct ParseResult {
        uint64_t jobId{0};
        std::optional<SceneImport> import;
        GPUMeshBuffers buffers;
        AllocatedBuffer staging;
        size_t vertexBytes{0}, indexBytes{0};
    };

    struct TextureResult {
        uint64_t jobId{0};
        uint32_t textureIndex{0};
        std::string key;
        std::optional<AllocatedImage> image;
        AllocatedBuffer staging;
        size_t stagingBytes{0};
        std::vector<VkBufferImageCopy> regions;
        bool generateMips{false};
    };

    struct UsedStaging {
        AllocatedBuffer buffer;
        size_t bytes;
    };

    enum class DecodeStatus { Ok, Failed, Stopped };

    // Worker side.
    void runImport(uint64_t jobId, const std::string& key);
    void runTexture(uint64_t jobId, uint32_t index, const TextureRequest& request);
    DecodeStatus decodeTexture(const TextureRequest& request, TextureResult& result);
    bool acquireStaging(size_t bytes);
    void releaseStaging(size_t bytes);

    // Main side.
    // Returns false when the texture slots it needs are released but the GPU still uses them: try again next frame.
    bool onImported(ParseResult& result);

    VulkanEngine* engine{nullptr};
    int whiteTexture{-1};  // slot for materials without a color or metal-rough texture
    std::unique_ptr<tf::Executor> executor;
    std::atomic<bool> stopping{false};

    std::mutex stagingMutex;
    std::condition_variable stagingCv;
    size_t liveStaging{0};

    std::mutex resultMutex;
    std::deque<ParseResult> parseResults;
    std::deque<TextureResult> textureResults;

    uint64_t nextJobId{1};
    std::unordered_map<uint64_t, std::unique_ptr<LoadJob>> jobs;
    RetireQueue<UsedStaging> usedStaging;
};
