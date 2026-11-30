#include "cpu_draw_list.h"

namespace {

void filterVisible(std::span<const uint32_t> ids, const std::vector<GpuSceneObject>& objects,
    const learning::FrustumPlanes& frustum, std::vector<uint32_t>& visibleIds)
{
    visibleIds.clear();
    for (uint32_t id : ids) {
        const auto& obj = objects[id];
        const auto bounds = learning::computeWorldBounds(obj.bounds.origin, obj.bounds.extents, obj.world);
        if (learning::isBoxPotentiallyVisible(bounds.center, bounds.halfExtents, frustum))
            visibleIds.push_back(id);
    }
}

} // namespace

std::span<const uint32_t> CpuDrawList::prepare(const GpuScene& scene, const glm::vec3& cameraPos,
    const learning::FrustumPlanes* frustum)
{
    const auto& objects = scene.objects();
    auto opaqueIds = scene.opaqueIds();
    std::span<const uint32_t> transparentIds = scene.transparentIds();
    if (frustum) {
        filterVisible(opaqueIds, objects, *frustum, visibleOpaqueIds_);
        filterVisible(transparentIds, objects, *frustum, visibleTransparentIds_);
        opaqueIds = visibleOpaqueIds_;
        transparentIds = visibleTransparentIds_;
    }

    sortFarToNear(transparentIds, objects, cameraPos, transparentSortKeys_);
    return opaqueIds;
}
