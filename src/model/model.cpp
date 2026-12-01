//
// Created by jpabl on 30/09/2024.
//

#include "model.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <ostream>
#include <stb_image.h>
#include <assimp/Importer.hpp>
#include <assimp/metadata.h>
#include <assimp/postprocess.h>
#include <glm/gtc/type_ptr.hpp>

namespace {

glm::mat4 toGlm(const aiMatrix4x4& m)
{
    // aiMatrix4x4 is row-major, glm is column-major.
    return glm::transpose(glm::make_mat4(&m.a1));
}

// Rotates the file's up/right axes onto the engine's (+Y up, +X right, right-handed).
// Formats that don't record axes (and FBX files that already are Y-up/X-right) give identity.
glm::mat4 axisConversion(const aiScene* scene)
{
    if (!scene->mMetaData) return glm::mat4(1.f);

    int32_t upAxis = 1, upSign = 1, coordAxis = 0, coordSign = 1;
    scene->mMetaData->Get("UpAxis", upAxis);
    scene->mMetaData->Get("UpAxisSign", upSign);
    scene->mMetaData->Get("CoordAxis", coordAxis);
    scene->mMetaData->Get("CoordAxisSign", coordSign);
    if (upAxis < 0 || upAxis > 2 || coordAxis < 0 || coordAxis > 2 || upAxis == coordAxis) return glm::mat4(1.f);

    glm::vec3 up(0.f), right(0.f);
    up[upAxis] = upSign < 0 ? -1.f : 1.f;
    right[coordAxis] = coordSign < 0 ? -1.f : 1.f;
    const glm::vec3 front = glm::cross(right, up);

    // Rows are the file's basis expressed in engine axes: engine = M * file.
    glm::mat4 m(1.f);
    for (int c = 0; c < 3; c++) {
        m[c][0] = right[c];
        m[c][1] = up[c];
        m[c][2] = front[c];
    }
    return m;
}

bool hasDdsExtension(const char* path)
{
    const std::string ext = std::filesystem::path(path).extension().string();
    return ext.size() == 4 && std::tolower(ext[1]) == 'd' && std::tolower(ext[2]) == 'd' && std::tolower(ext[3]) == 's';
}

} // namespace

Model::Model(const std::string& filePath) {
    overallPath = (std::filesystem::path(filePath).parent_path() / "").string();

    Assimp::Importer importer;
    // FlipUVs: FBX/OBJ put v=0 at the bottom, Vulkan samples image row 0 (the top of the file) at v=0.
    unsigned int flags = aiProcess_Triangulate | aiProcess_GenNormals | aiProcess_JoinIdenticalVertices | aiProcess_SortByPType
        | aiProcess_FlipUVs;
    const aiScene* scene = importer.ReadFile(filePath, flags);

    if (scene == nullptr) {
        std::cerr << "Failed to load model " << filePath << std::endl;
        std::cerr << importer.GetErrorString() << std::endl;
        return;
    }
    populateMeshBuffer(scene);
    populateInstances(scene);
    populateTextures(scene);
    loaded = true;
}

void Model::populateMeshBuffer(const aiScene* scene) {
    for (unsigned int i = 0; i < scene->mNumMeshes; i++) {
        aiMesh* mesh = scene->mMeshes[i];
        Mesh newMesh;
        newMesh.materialIndex = mesh->mMaterialIndex;
        newMesh.name = mesh->mName.C_Str();
        newMesh.vertices.resize(mesh->mNumVertices);
        newMesh.indices.resize(mesh->mNumFaces * 3);
        for (unsigned int i = 0; i < mesh->mNumVertices; i++) {
            Vertex vertex;
            vertex.position.x = mesh->mVertices[i].x;
            vertex.position.y = mesh->mVertices[i].y;
            vertex.position.z = mesh->mVertices[i].z;
            if (mesh->mNormals) {
                vertex.normal.x = mesh->mNormals[i].x;
                vertex.normal.y = mesh->mNormals[i].y;
                vertex.normal.z = mesh->mNormals[i].z;
            } else {
                vertex.normal = glm::vec3(0.f, 1.f, 0.f);
            }
            if (mesh->mTextureCoords[0]) {
                vertex.uv_x = mesh->mTextureCoords[0][i].x;
                vertex.uv_y = mesh->mTextureCoords[0][i].y;
            } else {
                vertex.uv_x = 0.f;
                vertex.uv_y = 0.f;
            }
            vertex.color = glm::vec4(1.f);

            newMesh.vertices[i] = vertex;
        }

        for (unsigned int i = 0; i < mesh->mNumFaces; i++) {
            aiFace& face = mesh->mFaces[i];
            for (unsigned int j = 0; j < face.mNumIndices; j++) {
                newMesh.indices[i * 3 + j] = face.mIndices[j];
            }
        }

        meshes.push_back(newMesh);
    }
}

void Model::populateInstances(const aiScene* scene) {
    if (!scene->mRootNode) return;

    struct Pending {
        const aiNode* node;
        glm::mat4 parentWorld;
    };
    std::vector<Pending> stack;
    stack.push_back({ scene->mRootNode, axisConversion(scene) });

    while (!stack.empty()) {
        const auto [node, parentWorld] = stack.back();
        stack.pop_back();

        const glm::mat4 world = parentWorld * toGlm(node->mTransformation);
        for (unsigned int i = 0; i < node->mNumMeshes; i++) {
            instances.push_back({ node->mMeshes[i], world });
        }
        for (unsigned int i = 0; i < node->mNumChildren; i++) {
            stack.push_back({ node->mChildren[i], world });
        }
    }
}

void Model::populateTextures(const aiScene *scene) {
    materialInfo.reserve(scene->mNumMaterials);

    // FBX "NormalMap" lands in NORMALS, "Bump" in HEIGHT; both are used as the normal map slot.
    std::vector<std::pair<aiTextureType, std::string>> textureTypes = {
        {aiTextureType_DIFFUSE, "texture_diffuse"},
        {aiTextureType_SPECULAR, "texture_specular"},
        {aiTextureType_NORMALS, "texture_normal"},
        {aiTextureType_HEIGHT, "texture_normal"},
        {aiTextureType_AMBIENT, "texture_height"},
        {aiTextureType_LIGHTMAP, "texture_ao"},
        {aiTextureType_METALNESS, "texture_metallic"},
        {aiTextureType_DIFFUSE_ROUGHNESS, "texture_roughness"}
    };

    for (unsigned int i = 0; i < scene->mNumMaterials; i++) {
        aiMaterial* material = scene->mMaterials[i];
        std::vector<std::string> allTexturePaths;
        std::vector<std::string> allTextureTypes;
        for (auto& [assimpType, typeName] : textureTypes) {
            auto texturePaths = loadMaterialTextures(scene, material, assimpType, typeName);
            allTexturePaths.insert(allTexturePaths.end(), texturePaths.begin(), texturePaths.end());
            for (auto path: texturePaths) {
                allTextureTypes.push_back(typeName);
            }
        }

        materialInfo.push_back(MaterialInfo(allTexturePaths, allTextureTypes));
    }
}

// Texture paths are authored on another machine and may use either separator: try the path as given
// (relative to the model), then the bare file name beside the model and in a Textures/ folder.
std::string Model::resolveTexturePath(const std::string& assimpPath) const {
    namespace fs = std::filesystem;
    std::string normalized = assimpPath;
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const fs::path given(normalized);
    const fs::path modelDir(overallPath);

    const fs::path candidates[] = {
        given.is_absolute() ? given : modelDir / given,
        modelDir / given.filename(),
        modelDir / "Textures" / given.filename(),
    };
    std::error_code ec;
    for (const auto& candidate : candidates) {
        if (fs::exists(candidate, ec)) return candidate.lexically_normal().string();
    }
    return candidates[0].lexically_normal().string();
}

std::vector<std::string> Model::loadMaterialTextures(const aiScene *scene, const aiMaterial *material, aiTextureType type,
    std::string typeName) {
    std::vector<std::string> materialTexturePaths;

    auto numTextures = material->GetTextureCount(type);
    materialTexturePaths.reserve(numTextures);
    for (unsigned int i = 0; i < numTextures; i++) {
        aiString str;
        material->GetTexture(type, i, &str);

        const aiTexture* embeddedTexture = scene->GetEmbeddedTexture(str.C_Str());
        const std::string finalPath = embeddedTexture ? overallPath + str.C_Str() : resolveTexturePath(str.C_Str());
        auto foundImage = alreadyLoadedImages.find(finalPath);
        if (foundImage == alreadyLoadedImages.end()) {
            std::optional<TextureInfo> textureResult;
            if (embeddedTexture && embeddedTexture->mHeight == 0) {
                // compressed image, mWidth is its size in bytes
                textureResult = loadTexture(finalPath.c_str(), embeddedTexture->pcData, embeddedTexture->mWidth);
            } else if (embeddedTexture) {
                // raw texels, converted to RGBA
                const size_t texelCount = static_cast<size_t>(embeddedTexture->mWidth) * embeddedTexture->mHeight;
                auto* pixels = static_cast<unsigned char*>(malloc(texelCount * 4));
                if (pixels) {
                    for (size_t t = 0; t < texelCount; t++) {
                        const aiTexel& texel = embeddedTexture->pcData[t];
                        pixels[t * 4 + 0] = texel.r;
                        pixels[t * 4 + 1] = texel.g;
                        pixels[t * 4 + 2] = texel.b;
                        pixels[t * 4 + 3] = texel.a;
                    }
                    TextureInfo rawInfo;
                    rawInfo.data = pixels;
                    rawInfo.width = embeddedTexture->mWidth;
                    rawInfo.height = embeddedTexture->mHeight;
                    rawInfo.channels = 4;
                    textureResult = std::move(rawInfo);
                }
            } else {
                textureResult = loadTexture(finalPath.c_str(), nullptr, 0);
            }

            if (textureResult.has_value()) {
                auto textureInfo = std::move(textureResult.value());
                textureInfo.type = typeName;
                textureInfo.path = finalPath;
                materialTexturePaths.push_back(finalPath);
                alreadyLoadedImages[finalPath] = std::move(textureInfo);
            }
        } else {
            materialTexturePaths.push_back(finalPath);
        }
    }

    return materialTexturePaths;
}

std::optional<TextureInfo> Model::loadDdsTexture(const char *path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        std::cerr << "Failed to open texture " << path << std::endl;
        return {};
    }
    const size_t fileSize = static_cast<size_t>(file.tellg());
    auto* bytes = static_cast<unsigned char*>(malloc(fileSize));
    if (!bytes) return {};
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes), static_cast<std::streamsize>(fileSize))) {
        std::cerr << "Failed to read texture " << path << std::endl;
        free(bytes);
        return {};
    }

    auto dds = parseDds(bytes, fileSize);
    if (!dds) {
        std::cerr << "Unsupported DDS texture (only 2D BC1-BC5/BC7 are supported) " << path << std::endl;
        free(bytes);
        return {};
    }

    TextureInfo info;
    info.data = bytes;
    info.width = static_cast<int>(dds->width);
    info.height = static_cast<int>(dds->height);
    info.channels = 4;
    info.path = path;
    info.dds = std::move(dds);
    return info;
}

std::optional<TextureInfo> Model::loadTexture(const char *path, void *dataBuffer, unsigned int bufferSize) {
    unsigned char* finalLoadedData = nullptr;
    TextureInfo info;
    if (dataBuffer && bufferSize != 0) {
        finalLoadedData = stbi_load_from_memory((const stbi_uc *)dataBuffer, bufferSize, &info.width, &info.height, &info.channels, 4);
    } else {
        if (hasDdsExtension(path)) return loadDdsTexture(path);
        finalLoadedData = stbi_load(path, &info.width, &info.height, &info.channels, 4);
        info.path = path;
    }

    if (!finalLoadedData) {
        std::cerr << "Failed to load texture " << path << std::endl;

        return {};
    }
    info.data = finalLoadedData;

    return info;
}
