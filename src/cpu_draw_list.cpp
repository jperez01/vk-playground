#include "cpu_draw_list.h"

namespace {

void filterVisible(std::span<const uint32_t> ids, const std::vector<GpuSceneObject>& objects,
                   const learning::FrustumPlanes& frustum, std::vector<uint32_t>& visibleIds) {
    visibleIds.clear();
    for (uint32_t id : ids) {
        const auto& bounds = objects[id].worldBounds;
        if (learning::isBoxPotentiallyVisible(bounds.center, bounds.halfExtents, frustum)) visibleIds.push_back(id);
    }
}

}  // namespace

std::span<const uint32_t> CpuDrawList::prepareUnculled(const GpuScene& scene, const glm::vec3& cameraPos) {
    sortFarToNear(scene.transparentIds(), scene.objects(), cameraPos, transparentSortKeys_);
    return scene.opaqueIds();
}

std::span<const uint32_t> CpuDrawList::prepareFrustumCulled(const GpuScene& scene, const glm::vec3& cameraPos,
                                                            const learning::FrustumPlanes& frustum) {
    const auto& objects = scene.objects();
    filterVisible(scene.opaqueIds(), objects, frustum, visibleOpaqueIds_);
    filterVisible(scene.transparentIds(), objects, frustum, visibleTransparentIds_);
    sortFarToNear(visibleTransparentIds_, objects, cameraPos, transparentSortKeys_);
    return visibleOpaqueIds_;
}

std::span<const uint32_t> CpuDrawList::prepareOpaqueCasters(const GpuScene& scene,
                                                            const learning::FrustumPlanes& frustum) {
    filterVisible(scene.opaqueIds(), scene.objects(), frustum, visibleOpaqueIds_);
    return visibleOpaqueIds_;
}
