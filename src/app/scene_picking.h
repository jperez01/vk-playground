// Viewport picking: a mouse ray tested against the oriented bounding boxes of the scene's mesh nodes.

#pragma once

#include <glm/glm.hpp>

#include <optional>

class GpuScene;
struct Node;

namespace Editor {

struct Ray {
    glm::vec3 origin;
    glm::vec3 direction;  // unit length
};

// Box in a node's local space.
struct LocalBox {
    glm::vec3 center;
    glm::vec3 halfExtents;
};

// Ray through `mouse` (screen pixels) of the viewport rect, for the engine's Vulkan reversed-depth projection
// (depth 1 at the camera, Y already flipped). `view` and `projection` are the matrices used for rendering.
Ray viewportRay(glm::vec2 mouse, glm::vec2 rectPosition, glm::vec2 rectSize, const glm::mat4& view,
                const glm::mat4& projection);

// Distance along the ray at which it enters `box` placed by `world`. Returns nothing on a miss, when the ray
// starts inside the box, or when `world` is not invertible.
std::optional<float> intersectBox(const Ray& ray, const glm::mat4& world, const LocalBox& box);

// The mesh node whose box the ray enters first, or nullptr.
const Node* pickNode(const GpuScene& scene, const Ray& ray);

// Box around the surfaces of `node` and its descendants, in `node`'s space; nothing when there is no geometry.
std::optional<LocalBox> nodeLocalBox(const Node& node);

}  // namespace Editor
