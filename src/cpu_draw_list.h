#pragma once

#include <cstdint>
#include <ranges>
#include <span>
#include <vector>

#include "gpu_scene.h"
#include <rendering_math.h>

// Per-frame CPU draw order. IDs index the same object table as the GPU draw path.
class CpuDrawList {
public:
    // A null frustum skips visibility tests but still sorts both lists.
    void prepare(const std::vector<GpuSceneObject>& objects, const glm::vec3& cameraPos,
        const learning::FrustumPlanes* frustum);

    // Views remain valid until the next prepare().
    std::span<const uint32_t> opaqueIds() const { return opaqueIds_; }
    auto transparentIds() const { return transparentSortKeys_ | std::views::values; }

private:
    std::vector<uint32_t> opaqueIds_;
    std::vector<uint32_t> visibleTransparentIds_;
    DistanceKeys transparentSortKeys_;
};
