#pragma once
#include <cstdint>

#include <array>
#include <glm/glm.hpp>

namespace learning {

struct FrustumPlane {
    glm::vec3 inwardNormal;  // Points toward the inside of the frustum.
    float offset;            // Plane value: dot(inwardNormal, point) + offset.
};

using FrustumPlanes = std::array<FrustumPlane, 6>;

struct WorldBounds {
    glm::vec3 center;       // Midpoint in world space.
    glm::vec3 halfExtents;  // Nonnegative half-width, half-height, and half-depth.
};

// center and nonnegative halfExtents describe a world-space box.
// Returns false only when one inward-facing plane excludes the entire box.
bool isBoxPotentiallyVisible(const glm::vec3& center, const glm::vec3& halfExtents, const FrustumPlanes& planes);

// viewProjection = projection * view, using Vulkan depth in [0, W].
// Returns unnormalized planes: left, right, Y lower, Y upper, depth lower, depth upper.
// Inputs must be finite and nondegenerate; infinite-far projections are out of scope.
FrustumPlanes extractFrustumPlanes(const glm::mat4& viewProjection);

// Transform local center and nonnegative half-extents by a finite affine matrix.
// Returns the world-axis-aligned enclosure of all eight transformed corners.
WorldBounds computeWorldBounds(const glm::vec3& localCenter, const glm::vec3& localHalfExtents,
                               const glm::mat4& worldTransform);

constexpr int kShadowCascadeCount = 3;  // matches SHADOW_CASCADE_COUNT in shaders/gpu_shared.h

struct ShadowCascadeInput {
    glm::mat4 view;            // camera view (world -> eye, camera looks down -Z)
    float fovY;                // radians
    float aspect;              // width / height
    float nearPlane;           // nearest distance a cascade covers
    float shadowDistance;      // farthest distance a cascade covers
    glm::vec3 lightDirection;  // direction the light travels
    glm::vec3 sceneCenter;     // bounding sphere of everything that may cast a shadow
    float sceneRadius;
    uint32_t mapSize;  // shadow map resolution in texels
};

struct ShadowCascadeSet {
    std::array<glm::mat4, kShadowCascadeCount> viewProj;  // world -> clip, depth in [0,1], closer to the light = larger
    std::array<float, kShadowCascadeCount> splitFar;      // far view distance of each cascade
    std::array<float, kShadowCascadeCount> texelWorldSize;
    std::array<float, kShadowCascadeCount> depthRange;  // world distance mapped across the depth range
};

// Stabilized cascaded shadow maps for a directional light: each cascade is a bounding-sphere fit of its camera
// sub-frustum with its center snapped to the texel grid, so shadows do not shimmer as the camera moves or turns.
ShadowCascadeSet computeShadowCascades(const ShadowCascadeInput& input);

}  // namespace learning
