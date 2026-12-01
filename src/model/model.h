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

struct Mesh {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::string name;
    unsigned int materialIndex;
};

// One placement of a mesh in the scene, with the full node-hierarchy transform baked in.
struct MeshInstance {
    uint32_t meshIndex;
    glm::mat4 worldTransform;
};

struct TextureInfo {
    // Allocated with malloc; release with stbi_image_free. Decoded RGBA8 pixels, or the whole DDS file when `dds` is set.
    unsigned char* data { nullptr };

    std::string path;
    std::string type;

    int width { 0 };
    int height { 0 };
    int channels { 0 };

    // Set for block-compressed textures; the mips are uploaded as stored in `data`.
    std::optional<DdsInfo> dds;
};

struct MaterialInfo {
    std::vector<std::string> texturePaths;
    std::vector<std::string> textureFileTypes;
};

class Model {
public:
    Model(const std::string& filePath);

    bool loaded { false };
    std::string overallPath;

    std::vector<Mesh> meshes;
    std::vector<MeshInstance> instances;
    std::vector<MaterialInfo> materialInfo;
    std::unordered_map<std::string, TextureInfo> alreadyLoadedImages;

private:
    void populateMeshBuffer(const aiScene* scene);
    void populateInstances(const aiScene* scene);
    void populateTextures(const aiScene* scene);

    std::string resolveTexturePath(const std::string& assimpPath) const;
    std::vector<std::string> loadMaterialTextures(const aiScene *scene, const aiMaterial *material, aiTextureType type, std::string typeName);
    std::optional<TextureInfo> loadTexture(const char* path, void* dataBuffer, unsigned int bufferSize);
    std::optional<TextureInfo> loadDdsTexture(const char* path);
};


#endif //MODEL_H
