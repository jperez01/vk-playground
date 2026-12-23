#include "gpu_scene.h"

#include "vk_images.h"
#include <vk_resources.h>

#include <algorithm>

namespace {

void refreshWorldTransform(GpuSceneObject& object) {
    object.world = object.node->worldTransform;
    object.worldBounds = learning::computeWorldBounds(object.bounds.origin, object.bounds.extents, object.world);
}

GPUObjectData makeObjectData(const GpuSceneObject& o) {
    return {o.world, glm::transpose(glm::inverse(o.world)), o.vertexAddress, o.materialAddress};
}

// Appends one object per surface of every MeshNode in the subtree; a node's surfaces stay contiguous.
void appendNodeObjects(const Node& node, std::vector<GpuSceneObject>& objects,
                       std::unordered_map<const Node*, NodeObjectRange>& ranges) {
    if (const auto* meshNode = dynamic_cast<const MeshNode*>(&node); meshNode && meshNode->mesh) {
        const MeshAsset& mesh = *meshNode->mesh;
        const uint32_t first = static_cast<uint32_t>(objects.size());
        for (const GeoSurface& s : mesh.surfaces) {
            objects.push_back({.node = &node,
                               .pipeline = s.material->data.pipeline,
                               .indexBuffer = mesh.meshBuffers->indexBuffer.buffer,
                               .indexCount = s.count,
                               .firstIndex = s.startIndex,
                               .transparent = s.material->data.passType == MaterialPass::Transparent,
                               .bounds = s.bounds,
                               .materialAddress = s.material->data.materialBuffer,
                               .vertexAddress = mesh.meshBuffers->vertexBufferAddress});
            refreshWorldTransform(objects.back());
        }
        if (!mesh.surfaces.empty()) {
            ranges[&node] = {first, static_cast<uint32_t>(mesh.surfaces.size())};
        }
    }
    for (const auto& child : node.children) {
        appendNodeObjects(*child, objects, ranges);
    }
}

}  // namespace

uint32_t appendToRun(std::vector<GpuDrawRun>& runs, const GpuSceneObject& o, uint32_t index) {
    if (runs.empty() || runs.back().pipeline != o.pipeline || runs.back().indexBuffer != o.indexBuffer) {
        runs.push_back({o.pipeline, o.indexBuffer, index, 0});
    }
    runs.back().length++;
    return static_cast<uint32_t>(runs.size() - 1);
}

static void sortByDrawState(std::span<uint32_t> ids, const std::vector<GpuSceneObject>& objects) {
    std::sort(ids.begin(), ids.end(), [&](const auto& iA, const auto& iB) {
        const GpuSceneObject& A = objects[iA];
        const GpuSceneObject& B = objects[iB];
        if (A.pipeline == B.pipeline) {
            return A.indexBuffer < B.indexBuffer;
        } else {
            return A.pipeline < B.pipeline;
        }
    });
}

void sortFarToNear(std::span<const uint32_t> ids, const std::vector<GpuSceneObject>& objects, glm::vec3 cameraPos,
                   DistanceKeys& keys) {
    keys.clear();
    for (uint32_t id : ids) {
        const GpuSceneObject& obj = objects[id];
        const glm::vec3 center = glm::vec3(obj.world * glm::vec4(obj.bounds.origin, 1.f));
        const glm::vec3 delta = center - cameraPos;
        keys.emplace_back(glm::dot(delta, delta), id);
    }
    std::sort(keys.begin(), keys.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
}

void GpuScene::init(VmaAllocator allocator) { allocator_ = allocator; }

void GpuScene::rebuild(const SceneMap& scenes, VkCommandBuffer cmd) {
    collectObjects(scenes);
    const std::vector<GPUCullWorkItem> opaqueWork = buildOpaqueWork();
    uploadPersistentBuffers(cmd, opaqueWork);
}

void GpuScene::collectObjects(const SceneMap& scenes) {
    objects_.clear();
    nodeObjectRanges_.clear();
    for (const auto& [name, scene] : scenes) {
        for (const auto& top : scene->topNodes) {
            appendNodeObjects(*top, objects_, nodeObjectRanges_);
        }
    }
    dirtyFlags_.assign(objects_.size(), 0);
    dirtyIds_.clear();
}

// Opaque work: every opaque object in (pipeline, index buffer) order, grouped into runs once per rebuild.
std::vector<GPUCullWorkItem> GpuScene::buildOpaqueWork() {
    opaqueIds_.clear();
    transparentIds_.clear();
    for (uint32_t id = 0; id < objects_.size(); id++) {
        (objects_[id].transparent ? transparentIds_ : opaqueIds_).push_back(id);
    }
    sortByDrawState(opaqueIds_, objects_);

    opaqueRuns_.clear();
    std::vector<GPUCullWorkItem> opaqueWork;
    opaqueWork.reserve(opaqueIds_.size());
    for (uint32_t item = 0; item < opaqueCount(); item++) {
        const uint32_t id = opaqueIds_[item];
        const uint32_t run = appendToRun(opaqueRuns_, objects_[id], item);
        opaqueWork.push_back({id, run, opaqueRuns_[run].start, 0});
    }
    return opaqueWork;
}

void GpuScene::uploadPersistentBuffers(VkCommandBuffer cmd, std::span<const GPUCullWorkItem> opaqueWork) {
    // Minimum of one element keeps every descriptor valid for the empty scene.
    constexpr VkBufferUsageFlags deviceStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const size_t entries = std::max<size_t>(objects_.size(), 1);
    // Assigning drops the previous buffers through the deletion queue, so frames still in flight keep using them.
    objectBuffer_ = vkutil::createBuffer(allocator_, sizeof(GPUObjectData) * entries, deviceStorage);
    cullDataBuffer_ = vkutil::createBuffer(allocator_, sizeof(GPUCullData) * entries, deviceStorage);
    opaqueWorkBuffer_ = vkutil::createBuffer(
        allocator_, sizeof(GPUCullWorkItem) * std::max<size_t>(opaqueIds_.size(), 1), deviceStorage);
    visibilityBuffer_ = vkutil::createBuffer(allocator_, sizeof(uint32_t) * entries, deviceStorage);

    if (objects_.empty()) return;
    // Nothing is known to be visible yet, so the first frame draws everything in the late pass.
    vkCmdFillBuffer(cmd, visibilityBuffer_.buffer, 0, VK_WHOLE_SIZE, 0);

    const size_t objectBytes = sizeof(GPUObjectData) * objects_.size();
    const size_t cullBytes = sizeof(GPUCullData) * objects_.size();
    const size_t workBytes = sizeof(GPUCullWorkItem) * opaqueWork.size();
    // The staging buffer dies at the end of this call; its deferred destruction outlives this frame's submit.
    AllocatedBuffer staging = vkutil::createBuffer(allocator_, objectBytes + cullBytes + workBytes,
                                                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
    auto* base = static_cast<char*>(staging.info.pMappedData);
    auto* objectData = reinterpret_cast<GPUObjectData*>(base);
    auto* cullData = reinterpret_cast<GPUCullData*>(base + objectBytes);
    for (size_t i = 0; i < objects_.size(); i++) {
        const GpuSceneObject& o = objects_[i];
        objectData[i] = makeObjectData(o);
        cullData[i] = {o.bounds.origin, o.indexCount, o.bounds.extents, o.firstIndex};
    }
    if (workBytes > 0) {
        memcpy(base + objectBytes + cullBytes, opaqueWork.data(), workBytes);
    }
    VK_CHECK(vmaFlushAllocation(allocator_, staging.allocation, 0, VK_WHOLE_SIZE));

    const VkBufferCopy objectCopy{0, 0, objectBytes};
    vkCmdCopyBuffer(cmd, staging.buffer, objectBuffer_.buffer, 1, &objectCopy);
    const VkBufferCopy cullCopy{objectBytes, 0, cullBytes};
    vkCmdCopyBuffer(cmd, staging.buffer, cullDataBuffer_.buffer, 1, &cullCopy);
    if (workBytes > 0) {
        const VkBufferCopy workCopy{objectBytes + cullBytes, 0, workBytes};
        vkCmdCopyBuffer(cmd, staging.buffer, opaqueWorkBuffer_.buffer, 1, &workCopy);
    }
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

void GpuScene::markTransformsDirty(const Node& node) {
    if (const auto it = nodeObjectRanges_.find(&node); it != nodeObjectRanges_.end()) {
        for (uint32_t id = it->second.first; id < it->second.first + it->second.count; id++) {
            if (!dirtyFlags_[id]) {
                dirtyFlags_[id] = 1;
                dirtyIds_.push_back(id);
            }
        }
    }
    for (const auto& child : node.children) {
        markTransformsDirty(*child);
    }
}

void GpuScene::flushDirty(VkCommandBuffer cmd, uint32_t slot) {
    if (dirtyIds_.empty()) return;
    std::sort(dirtyIds_.begin(), dirtyIds_.end());

    AllocatedBuffer& staging = staging_[slot];
    const size_t count = dirtyIds_.size();
    const size_t capacity = staging.size / sizeof(GPUObjectData);
    if (count > capacity) {
        size_t newCapacity = std::max<size_t>(capacity, 256);
        while (newCapacity < count) newCapacity *= 2;
        // Safe to replace: beginFrame already waited for this slot's previous GPU use.
        staging = vkutil::createBuffer(allocator_, sizeof(GPUObjectData) * newCapacity,
                                       VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
    }

    auto* staged = static_cast<GPUObjectData*>(staging.info.pMappedData);
    constexpr VkDeviceSize stride = sizeof(GPUObjectData);
    copyRegions_.clear();
    for (size_t i = 0; i < count; i++) {
        const uint32_t id = dirtyIds_[i];
        GpuSceneObject& object = objects_[id];
        refreshWorldTransform(object);
        staged[i] = makeObjectData(object);
        // Staging is packed in id order, so adjacent ids make adjacent source ranges too.
        if (!copyRegions_.empty() && copyRegions_.back().dstOffset + copyRegions_.back().size == id * stride) {
            copyRegions_.back().size += stride;
        } else {
            copyRegions_.push_back({i * stride, id * stride, stride});
        }
        dirtyFlags_[id] = 0;
    }
    dirtyIds_.clear();
    VK_CHECK(vmaFlushAllocation(allocator_, staging.allocation, 0, stride * count));

    constexpr VkPipelineStageFlags2 shaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    // Earlier submissions' shader reads of the object buffer must finish before the copy overwrites it.
    vkutil::memoryBarrier(cmd, shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBuffer(cmd, staging.buffer, objectBuffer_.buffer, static_cast<uint32_t>(copyRegions_.size()),
                    copyRegions_.data());
    vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, shaderStages,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
}

void GpuScene::release() {
    objects_.clear();
    nodeObjectRanges_.clear();
    dirtyFlags_.clear();
    dirtyIds_.clear();
    opaqueRuns_.clear();
    transparentIds_.clear();
    opaqueIds_.clear();
    objectBuffer_ = {};
    cullDataBuffer_ = {};
    opaqueWorkBuffer_ = {};
    visibilityBuffer_ = {};
    for (auto& staging : staging_) staging = {};
}
