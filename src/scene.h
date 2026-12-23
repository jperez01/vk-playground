// Scene graph types shared by the loaders and the renderer.

#pragma once

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <vk_types.h>

class VulkanEngine;

struct Bounds {
    glm::vec3 origin;
    glm::vec3 extents;
};

enum class LightType : uint8_t { Directional = LIGHT_TYPE_DIRECTIONAL, Point = LIGHT_TYPE_POINT, Spot = LIGHT_TYPE_SPOT };

// An analytic light in world space, as imported. Not attached to a node: editing node transforms does not move it.
struct SceneLight {
    std::string name;
    LightType type { LightType::Point };
    glm::vec3 position { 0.f };             // world units; unused for Directional
    glm::vec3 direction { 0.f, -1.f, 0.f }; // world space, normalized, direction the light travels; unused for Point
    glm::vec3 color { 1.f };                // linear, largest component 1
    float intensity { 1.f };                // file units: Directional = irradiance scale, Point/Spot = intensity at 1 meter
    float range { 20.f };                   // meters; Point/Spot contribute nothing beyond it
    float innerConeAngle { 0.f };           // half angles in radians, Spot only, inner <= outer
    float outerConeAngle { 0.785398f };
    bool enabled { true };
    bool emissive { false };                // generated from an emissive surface at import, not authored in the file
};

struct GLTFMaterial {
    MaterialInstance data;
};

struct GeoSurface {
    uint32_t startIndex;
    uint32_t count;
    Bounds bounds;
	std::shared_ptr<GLTFMaterial> material;
};

struct MeshAsset {
    std::string name;

    std::vector<GeoSurface> surfaces;
    std::shared_ptr<GPUMeshBuffers> meshBuffers;
};

// implementation of a drawable scene node.
// the scene node can hold children and will also keep a transform to propagate
// to them
struct Node {

    // parent pointer must be a weak pointer to avoid circular dependencies
    std::weak_ptr<Node> parent;
    std::vector<std::shared_ptr<Node>> children;

    glm::mat4 localTransform;
    glm::mat4 worldTransform;

    void refreshTransform(const glm::mat4& parentMatrix)
    {
        worldTransform = parentMatrix * localTransform;
        for (auto c : children) {
            c->refreshTransform(worldTransform);
        }
    }

    virtual ~Node() = default;
};

struct MeshNode : public Node {

	std::shared_ptr<MeshAsset> mesh;
};

struct LoadedScene {
    // Non-owning; the engine clears its scenes before destroying its GPU state.
    VulkanEngine* owner { nullptr };


    std::vector<SceneLight> lights;
    float unitsPerMeter { 1.f }; // world units per meter for this file's coordinates

    // storage for all the data on a given gltf file
    std::unordered_map<std::string, std::shared_ptr<MeshAsset>> meshes;
    std::unordered_map<std::string, std::shared_ptr<Node>> nodes;
    std::unordered_map<std::string, AllocatedImage> images;
    std::unordered_map<std::string, std::shared_ptr<GLTFMaterial>> materials;

    // nodes that dont have a parent, for iterating through the file in tree order
    std::vector<std::shared_ptr<Node>> topNodes;

    AllocatedBuffer materialDataBuffer;

    std::vector<int> textureSlots; // global texture slots this scene owns

    ~LoadedScene() { clearAll(); };

private:

    void clearAll();
};
