//
// Created by jpabl on 30/09/2024.
//

#ifndef MODEL_H
#define MODEL_H

#include <assimp/scene.h>
#include <glm/glm.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "dds.h"
#include "vk_types.h"
#include "scene.h"
#include "scene_import.h" // NodeImport

struct Mesh {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::string name;
    unsigned int materialIndex;
    glm::vec3 boundsMin { 0.f }, boundsMax { 0.f };
};

struct TextureRef {
    std::string path;                    // resolved file path, or overallPath + embedded name
    std::vector<unsigned char> encoded;  // embedded compressed bytes (aiTexture mHeight == 0)
    std::vector<unsigned char> rgba;     // embedded raw texels as RGBA8 (aiTexture mHeight != 0)
    uint32_t width { 0 }, height { 0 };
};

enum class AlphaMode : uint8_t { Opaque, Mask, Blend };

struct MetalRoughFactors {
    glm::vec4 baseColor { 1.f }; // linear; a is opacity
    float metallic { 1.f };
    float roughness { 1.f };
};

struct MaterialInfo {
    std::string name;
    bool gltf { false };                         // maps follow the glTF conventions
    float normalScale { 1.f }, occlusionStrength { 1.f };
    AlphaMode alphaMode { AlphaMode::Opaque }; // glTF only, as are the two fields below
    float alphaCutoff { 0.5f };
    bool twoSided { false };
    std::optional<MetalRoughFactors> metalRough; // glTF metallic-roughness materials only
    std::vector<uint32_t> textureIndices;
    std::vector<std::string> textureFileTypes;
    std::vector<SamplerDesc> textureSamplers;
    glm::vec3 emissive { 0.f }; // linear emitted radiance color; zero when the file has none
};

class Model {
public:
    Model(const std::string& filePath);

    bool loaded { false };
    std::string overallPath;

    std::vector<Mesh> meshes;
    std::vector<NodeImport> nodes;
    std::vector<MaterialInfo> materialInfo;
    std::vector<TextureRef> textures;
    std::vector<SceneLight> lights;
    float unitsPerMeter { 1.f };

private:
    std::unordered_map<std::string, uint32_t> textureIndexByPath;
    // Fills `meshes` with the triangle meshes; returns each aiMesh's index there, or nothing for points and lines.
    std::vector<std::optional<uint32_t>> populateMeshBuffer(const aiScene* scene, bool gltf);
    // Nodes that share a light's name, in the order a post-order walk visits them.
    using LightNodes = std::unordered_map<std::string, std::vector<int32_t>>;
    LightNodes populateNodes(const aiScene* scene, const std::vector<std::optional<uint32_t>>& meshIndices, bool fbx);
    void populateLights(const aiScene* scene, const LightNodes& lightNodes, bool fbx);
    void populateTextures(const aiScene* scene, bool gltf);

    std::string resolveTexturePath(const std::string& assimpPath) const;
    std::vector<uint32_t> loadMaterialTextures(const aiScene *scene, const aiMaterial *material, aiTextureType type);
};


#endif //MODEL_H
