#include "scene_picking.h"

#include "gpu_scene.h"
#include "scene.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Editor {

Ray viewportRay(glm::vec2 mouse, glm::vec2 rectPosition, glm::vec2 rectSize, const glm::mat4& view,
                const glm::mat4& projection) {
    const glm::vec2 ndc = (mouse - rectPosition) / rectSize * 2.f - 1.f;
    const glm::mat4 inverseViewProjection = glm::inverse(projection * view);
    auto unproject = [&](float depth) {
        const glm::vec4 p = inverseViewProjection * glm::vec4(ndc, depth, 1.f);
        return glm::vec3(p) / p.w;
    };
    const glm::vec3 nearPoint = unproject(1.f);
    const glm::vec3 farPoint = unproject(0.f);
    return {glm::vec3(glm::inverse(view)[3]), glm::normalize(farPoint - nearPoint)};
}

std::optional<float> intersectBox(const Ray& ray, const glm::mat4& world, const LocalBox& box) {
    const glm::mat4 inverseWorld = glm::inverse(world);
    // Transforming the ray linearly keeps t the same in local and world space.
    const glm::vec3 origin = glm::vec3(inverseWorld * glm::vec4(ray.origin, 1.f));
    const glm::vec3 direction = glm::vec3(inverseWorld * glm::vec4(ray.direction, 0.f));
    if (!std::isfinite(origin.x + origin.y + origin.z + direction.x + direction.y + direction.z)) return std::nullopt;

    float enter = -std::numeric_limits<float>::infinity();
    float exit = std::numeric_limits<float>::infinity();
    for (int axis = 0; axis < 3; axis++) {
        const float low = box.center[axis] - box.halfExtents[axis];
        const float high = box.center[axis] + box.halfExtents[axis];
        if (std::abs(direction[axis]) < 1e-12f) {
            if (origin[axis] < low || origin[axis] > high) return std::nullopt;
            continue;
        }
        float t0 = (low - origin[axis]) / direction[axis];
        float t1 = (high - origin[axis]) / direction[axis];
        if (t0 > t1) std::swap(t0, t1);
        enter = std::max(enter, t0);
        exit = std::min(exit, t1);
    }
    if (enter > exit || enter < 0.f) return std::nullopt;
    return enter;
}

const Node* pickNode(const GpuScene& scene, const Ray& ray) {
    const Node* best = nullptr;
    float bestDistance = std::numeric_limits<float>::infinity();
    for (const GpuSceneObject& object : scene.objects()) {
        const auto distance =
            intersectBox(ray, object.node->worldTransform, {object.bounds.origin, object.bounds.extents});
        if (distance && *distance < bestDistance) {
            bestDistance = *distance;
            best = object.node;
        }
    }
    return best;
}

namespace {

// Grows [low, high] by the surfaces of `node`'s subtree; `toRoot` maps node space to the space of the box.
void growBounds(const Node& node, const glm::mat4& toRoot, glm::vec3& low, glm::vec3& high) {
    if (const auto* meshNode = dynamic_cast<const MeshNode*>(&node); meshNode && meshNode->mesh) {
        for (const GeoSurface& surface : meshNode->mesh->surfaces) {
            const auto bounds = learning::computeWorldBounds(surface.bounds.origin, surface.bounds.extents, toRoot);
            low = glm::min(low, bounds.center - bounds.halfExtents);
            high = glm::max(high, bounds.center + bounds.halfExtents);
        }
    }
    for (const auto& child : node.children) {
        growBounds(*child, toRoot * child->localTransform, low, high);
    }
}

}  // namespace

std::optional<LocalBox> nodeLocalBox(const Node& node) {
    glm::vec3 low(std::numeric_limits<float>::infinity());
    glm::vec3 high(-std::numeric_limits<float>::infinity());
    growBounds(node, glm::mat4(1.f), low, high);
    if (low.x > high.x) return std::nullopt;
    return LocalBox{(low + high) * 0.5f, (high - low) * 0.5f};
}

}  // namespace Editor
