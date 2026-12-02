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

struct Mesh {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::string name;
    unsigned int materialIndex;
    glm::vec3 boundsMin { 0.f }, boundsMax { 0.f };
};

// One placement of a mesh in the scene, with the full node-hierarchy transform baked in.
struct MeshInstance {
    uint32_t meshIndex;
    glm::mat4 worldTransform;
};

struct TextureRef {
    std::string path;                    // resolved file path, or overallPath + embedded name
    std::string type;                    // type name of the first material reference ("texture_diffuse", ...)
    std::vector<unsigned char> encoded;  // embedded compressed bytes (aiTexture mHeight == 0)
    std::vector<unsigned char> rgba;     // embedded raw texels as RGBA8 (aiTexture mHeight != 0)
    uint32_t width { 0 }, height { 0 };
};

struct MaterialInfo {
    std::vector<uint32_t> textureIndices;
    std::vector<std::string> textureFileTypes;
    glm::vec3 emissive { 0.f }; // linear emitted radiance color; zero when the file has none
    float opacity { 1.f };      // 1 = opaque
};

class Model {
public:
    Model(const std::string& filePath);

    bool loaded { false };
    std::string overallPath;

    std::vector<Mesh> meshes;
    std::vector<MeshInstance> instances;
    std::vector<MaterialInfo> materialInfo;
    std::vector<TextureRef> textures;
    std::vector<SceneLight> lights;
    float unitsPerMeter { 1.f };

private:
    std::unordered_map<std::string, uint32_t> textureIndexByPath;
    void populateMeshBuffer(const aiScene* scene);
    std::unordered_map<std::string, glm::mat4> populateInstances(const aiScene* scene);
    void populateLights(const aiScene* scene, const std::unordered_map<std::string, glm::mat4>& lightNodeWorlds, bool fbx);
    void populateTextures(const aiScene* scene);

    std::string resolveTexturePath(const std::string& assimpPath) const;
    std::vector<uint32_t> loadMaterialTextures(const aiScene *scene, const aiMaterial *material, aiTextureType type, std::string typeName);
};


#endif //MODEL_H
