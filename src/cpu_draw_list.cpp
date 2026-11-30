#include "cpu_draw_list.h"

void CpuDrawList::prepare(const std::vector<GpuSceneObject>& objects, const glm::vec3& cameraPos,
    const learning::FrustumPlanes* frustum)
{
    opaqueIds_.clear();
    visibleTransparentIds_.clear();
    for (uint32_t id = 0; id < objects.size(); id++) {
        const GpuSceneObject& obj = objects[id];
        if (frustum) {
            const auto bounds = learning::computeWorldBounds(
                obj.bounds.origin, obj.bounds.extents, obj.world);
            if (!learning::isBoxPotentiallyVisible(bounds.center, bounds.halfExtents, *frustum))
                continue;
        }
        (obj.transparent ? visibleTransparentIds_ : opaqueIds_).push_back(id);
    }

    sortByDrawState(opaqueIds_, objects);
    sortFarToNear(visibleTransparentIds_, objects, cameraPos, transparentSortKeys_);
}
