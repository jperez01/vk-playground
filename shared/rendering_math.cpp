#include <algorithm>
#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include "rendering_math.h"

namespace learning {

// Box midpoint and nonnegative half-sizes are in world space.
// Reject only when one inward-facing plane excludes the entire box.
bool isBoxPotentiallyVisible(
    const glm::vec3& center,
    const glm::vec3& halfExtents,
    const FrustumPlanes& planes) {
    for (const auto& plane : planes)
    {
        auto centerValue = glm::dot(plane.inwardNormal, center) + plane.offset;
        auto radius = glm::dot(glm::abs(plane.inwardNormal) , halfExtents);

        auto largestValue = centerValue + radius;

        if (largestValue < 0) return false;
    }

    return true;
}

// viewProjection = projection * view, with Vulkan depth in [0, W].
// Plane order: left, right, Y lower, Y upper, depth lower, depth upper.
// Inputs are finite and nondegenerate; infinite-far projections are out of scope.
// Each row maps a world-space point to one clip-space component.
// Combining rows rewrites a clip boundary as a world-space plane equation.
FrustumPlanes extractFrustumPlanes(const glm::mat4& viewProjection)
{
    // GLM indexes [column][row], so gather each row explicitly.
    const glm::vec4 rowX(viewProjection[0][0], viewProjection[1][0],
                         viewProjection[2][0], viewProjection[3][0]);
    const glm::vec4 rowY(viewProjection[0][1], viewProjection[1][1],
                         viewProjection[2][1], viewProjection[3][1]);
    const glm::vec4 rowZ(viewProjection[0][2], viewProjection[1][2],
                         viewProjection[2][2], viewProjection[3][2]);
    const glm::vec4 rowW(viewProjection[0][3], viewProjection[1][3],
                         viewProjection[2][3], viewProjection[3][3]);

    const auto makePlane = [](const glm::vec4& coefficients) {
        return FrustumPlane{glm::vec3(coefficients), coefficients.w};
    };

    // Vulkan clip inequalities are nonnegative on the inside.
    // Depth names remain lower/upper because reversed-Z exchanges near/far.
    return {{
        makePlane(rowW + rowX), // clipW + clipX >= 0: left
        makePlane(rowW - rowX), // clipW - clipX >= 0: right
        makePlane(rowW + rowY), // clipW + clipY >= 0: Y lower
        makePlane(rowW - rowY), // clipW - clipY >= 0: Y upper
        makePlane(rowZ),        // clipZ >= 0: depth lower
        makePlane(rowW - rowZ), // clipW - clipZ >= 0: depth upper
    }};
}

// For an affine map A*x+t, each output axis reaches sum(abs(A_ij)*extent_j)
// on either side of the transformed center.
WorldBounds computeWorldBounds(
    const glm::vec3& localCenter,
    const glm::vec3& localHalfExtents,
    const glm::mat4& worldTransform)
{
    const glm::vec3 center(worldTransform * glm::vec4(localCenter, 1.f));
    const glm::vec3 halfExtents =
        glm::abs(glm::vec3(worldTransform[0])) * localHalfExtents.x +
        glm::abs(glm::vec3(worldTransform[1])) * localHalfExtents.y +
        glm::abs(glm::vec3(worldTransform[2])) * localHalfExtents.z;
    return {center, halfExtents};
}

ShadowCascadeSet computeShadowCascades(const ShadowCascadeInput& in)
{
    ShadowCascadeSet out {};
    const glm::vec3 dir = glm::normalize(in.lightDirection);
    const glm::vec3 upHint = std::abs(dir.y) > 0.99f ? glm::vec3(1.f, 0.f, 0.f) : glm::vec3(0.f, 1.f, 0.f);
    // Shared rotation (eye at the origin) used to snap each cascade's center to its texel grid.
    const glm::mat4 lightRotation = glm::lookAt(glm::vec3(0.f), dir, upHint);
    const glm::mat4 lightRotationInverse = glm::inverse(lightRotation);

    const glm::mat4 inverseView = glm::inverse(in.view);
    const glm::vec3 cameraPos(inverseView[3]);
    const glm::vec3 right = glm::normalize(glm::vec3(inverseView[0]));
    const glm::vec3 up = glm::normalize(glm::vec3(inverseView[1]));
    const glm::vec3 forward = -glm::normalize(glm::vec3(inverseView[2]));
    const float tanY = std::tan(in.fovY * 0.5f);
    const float tanX = tanY * in.aspect;

    // Blend of logarithmic and uniform split distances.
    const float lambda = 0.7f;
    const float splitNear = in.nearPlane;
    float previousSplit = splitNear;
    for (int i = 0; i < kShadowCascadeCount; i++) {
        const float p = static_cast<float>(i + 1) / static_cast<float>(kShadowCascadeCount);
        const float logarithmic = splitNear * std::pow(in.shadowDistance / splitNear, p);
        const float uniform = splitNear + (in.shadowDistance - splitNear) * p;
        const float split = glm::mix(uniform, logarithmic, lambda);

        glm::vec3 corners[8];
        int cornerCount = 0;
        for (const float d : { previousSplit, split }) {
            const glm::vec3 center = cameraPos + forward * d;
            const float hx = tanX * d;
            const float hy = tanY * d;
            for (const float sx : { -1.f, 1.f }) {
                for (const float sy : { -1.f, 1.f }) {
                    corners[cornerCount++] = center + right * (hx * sx) + up * (hy * sy);
                }
            }
        }

        // The sphere radius only depends on the split distances, so the map keeps a constant size under rotation.
        glm::vec3 sphereCenter(0.f);
        for (const glm::vec3& corner : corners) sphereCenter += corner;
        sphereCenter /= 8.f;
        float radius = 0.f;
        for (const glm::vec3& corner : corners) radius = std::max(radius, glm::distance(corner, sphereCenter));
        radius = std::ceil(radius * 16.f) / 16.f;

        const float texelSize = 2.f * radius / static_cast<float>(in.mapSize);
        glm::vec3 centerLight(lightRotation * glm::vec4(sphereCenter, 1.f));
        centerLight.x = std::floor(centerLight.x / texelSize) * texelSize;
        centerLight.y = std::floor(centerLight.y / texelSize) * texelSize;
        const glm::vec3 snappedCenter(lightRotationInverse * glm::vec4(centerLight, 1.f));

        // Casters between the light and the cascade can lie anywhere in the scene.
        const float casterRange = std::max(radius, glm::distance(snappedCenter, in.sceneCenter) + in.sceneRadius);
        const glm::vec3 eye = snappedCenter - dir * casterRange;
        const float depthRange = casterRange + radius;
        const glm::mat4 lightView = glm::lookAt(eye, snappedCenter, upHint);
        // Swapped near/far gives reverse depth like the camera: closer to the light = larger.
        const glm::mat4 lightProj = glm::ortho(-radius, radius, -radius, radius, depthRange, 0.f);

        out.viewProj[i] = lightProj * lightView;
        out.splitFar[i] = split;
        out.texelWorldSize[i] = texelSize;
        out.depthRange[i] = depthRange;
        previousSplit = split;
    }
    return out;
}

} // namespace learning
