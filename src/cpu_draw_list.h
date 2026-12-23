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
    // Borrows the scene's opaque IDs until the scene is rebuilt or released.
    std::span<const uint32_t> prepareUnculled(const GpuScene& scene, const glm::vec3& cameraPos);

    // Returns filtered opaque IDs until the next prepareFrustumCulled() call.
    std::span<const uint32_t> prepareFrustumCulled(const GpuScene& scene, const glm::vec3& cameraPos,
                                                   const learning::FrustumPlanes& frustum);

    // Opaque IDs inside `frustum` only, for depth-only passes such as shadow casters; transparent objects and the
    // transparent sort are left alone. Valid until the next prepare call.
    std::span<const uint32_t> prepareOpaqueCasters(const GpuScene& scene, const learning::FrustumPlanes& frustum);

    // View remains valid until either preparation method is called again.
    auto transparentIds() const { return transparentSortKeys_ | std::views::values; }

private:
    std::vector<uint32_t> visibleOpaqueIds_;
    std::vector<uint32_t> visibleTransparentIds_;
    DistanceKeys transparentSortKeys_;
};
