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
    // Returns the opaque draw order. With no frustum it borrows the scene's list directly.
    // Valid until the next prepare() or scene rebuild.
    std::span<const uint32_t> prepare(const GpuScene& scene, const glm::vec3& cameraPos,
        const learning::FrustumPlanes* frustum);

    // View remains valid until the next prepare().
    auto transparentIds() const { return transparentSortKeys_ | std::views::values; }

private:
    std::vector<uint32_t> visibleOpaqueIds_;
    std::vector<uint32_t> visibleTransparentIds_;
    DistanceKeys transparentSortKeys_;
};
