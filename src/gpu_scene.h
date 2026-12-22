// GpuScene: the persistent GPU-side view of the loaded scenes. One GpuSceneObject per (MeshNode, surface),
// a device-local object table plus cull inputs, opaque draw runs, and per-slot staging for transform updates.
// Rebuilt only when the scene structure changes; the GPU is never waited on.

#pragma once

#include <vk_types.h>

#include <array>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rendering_math.h>

#include "frame_overlap.h"
#include "scene.h"
#include "upload_batch.h"

// One drawable surface of a MeshNode in the persistent GPU scene. The object's id is its index in
// GpuScene::objects() and its index in the device-local object buffer; draws pass it as firstInstance.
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
    learning::WorldBounds worldBounds; // CPU culling cache; refreshed together with world
};

struct NodeObjectRange {
    uint32_t first;
    uint32_t count;
};

// A maximal run of consecutive work items sharing pipeline and index buffer, submitted as one indirect call.
// Opaque runs are compacted by the culling shader and counted per run index; transparent runs keep their
// records in place so back-to-front order survives.
struct GpuDrawRun {
    MaterialPipeline* pipeline;
    VkBuffer indexBuffer;
    uint32_t start;            // first record of the run
    uint32_t length;           // records in the run
};

// (squared view distance, object id), sorted far to near by sortFarToNear.
using DistanceKeys = std::vector<std::pair<float, uint32_t>>;

// Appends work item `index` to a run list, starting a new run when the pipeline or index buffer changes.
// Returns the index of the run that holds it.
uint32_t appendToRun(std::vector<GpuDrawRun>& runs, const GpuSceneObject& o, uint32_t index);

// Far-to-near order by squared distance from the camera to each object's world-space origin.
void sortFarToNear(std::span<const uint32_t> ids, const std::vector<GpuSceneObject>& objects,
    glm::vec3 cameraPos, DistanceKeys& keys);

class GpuScene {
public:
    using SceneMap = std::unordered_map<std::string, std::shared_ptr<LoadedScene>>;

    void init(VmaAllocator allocator);

    // Rebuilds the table, runs and persistent buffers from `scenes`, recording the uploads into `cmd`. Frames already
    // in flight keep the old buffers (released through the deletion queue); every frame slot must rebind
    // objectBuffer()/cullDataBuffer()/opaqueWorkBuffer() (GpuCuller::resizeSlot, object binding) before it next records.
    void rebuild(const SceneMap& scenes, VkCommandBuffer cmd);

    // Marks every object of `node` and its descendants for re-upload of world/normal matrices.
    void markTransformsDirty(const Node& node);

    // Refreshes cached world transforms and bounds, and records the GPU object-buffer copies
    // through the slot's staging buffer, outside rendering and before any reads in this submission.
    // The slot's previous GPU use must have been waited on.
    void flushDirty(VkCommandBuffer cmd, uint32_t slot);

    // Drops all objects and buffers. The GPU must be idle.
    void release();

    bool empty() const { return objects_.empty(); }
    const std::vector<GpuSceneObject>& objects() const { return objects_; }
    // Opaque runs over opaqueWorkBuffer order.
    const std::vector<GpuDrawRun>& opaqueRuns() const { return opaqueRuns_; }
    // Opaque IDs in pipeline/index-buffer order; rebuilt with the object table.
    std::span<const uint32_t> opaqueIds() const { return opaqueIds_; }
    uint32_t opaqueCount() const { return static_cast<uint32_t>(opaqueIds_.size()); }
    // Transparent object ids in table order, for per-frame sorting.
    const std::vector<uint32_t>& transparentIds() const { return transparentIds_; }

    // GPUObjectData per object (GLOBAL_BINDING_OBJECTS / CULL_BINDING_OBJECTS in shaders/gpu_shared.h), device-local.
    // Sized exactly to objects() (minimum one entry so descriptors are always valid).
    VkBuffer objectBuffer() const { return objectBuffer_.buffer; }
    // Persistent cull inputs, device-local, minimum one element: GPUCullData per object id,
    // and GPUCullWorkItem per opaque object in draw order.
    VkBuffer cullDataBuffer() const { return cullDataBuffer_.buffer; }
    VkBuffer opaqueWorkBuffer() const { return opaqueWorkBuffer_.buffer; }
    // One uint per object id: nonzero when the last late cull found it visible (recorded for opaque objects only).
    // GPU-only, zeroed by rebuild.
    VkBuffer visibilityBuffer() const { return visibilityBuffer_.buffer; }

private:
    void collectObjects(const SceneMap& scenes);
    // Splits ids into opaque (draw-state order) and transparent, fills opaqueRuns_, returns the opaque work items.
    std::vector<GPUCullWorkItem> buildOpaqueWork();
    void uploadPersistentBuffers(VkCommandBuffer cmd, std::span<const GPUCullWorkItem> opaqueWork);

    VmaAllocator allocator_ { VK_NULL_HANDLE };

    std::vector<GpuSceneObject> objects_;
    std::unordered_map<const Node*, NodeObjectRange> nodeObjectRanges_;
    std::vector<uint8_t> dirtyFlags_; // per object id; dedupes dirtyIds_
    std::vector<uint32_t> dirtyIds_;
    std::vector<VkBufferCopy> copyRegions_; // scratch for flushDirty, reused across frames

    std::vector<GpuDrawRun> opaqueRuns_;
    std::vector<uint32_t> opaqueIds_;
    std::vector<uint32_t> transparentIds_;

    AllocatedBuffer objectBuffer_;
    AllocatedBuffer cullDataBuffer_;
    AllocatedBuffer opaqueWorkBuffer_;
    AllocatedBuffer visibilityBuffer_;
    // Host-visible source of each slot's dirty-object uploads into objectBuffer_; grows by doubling.
    std::array<AllocatedBuffer, FRAME_OVERLAP> staging_;
};
