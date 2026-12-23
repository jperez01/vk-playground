//
// Created by jpabl on 30/09/2024.
//

#include "model.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <ostream>
#include <execution>
#include <numeric>
#include <assimp/GltfMaterial.h>
#include <assimp/Importer.hpp>
#include <assimp/metadata.h>
#include <assimp/postprocess.h>
#include <glm/gtc/type_ptr.hpp>

namespace {

glm::mat4 toGlm(const aiMatrix4x4& m) {
    // aiMatrix4x4 is row-major, glm is column-major.
    return glm::transpose(glm::make_mat4(&m.a1));
}

// Rotates the file's up/right axes onto the engine's (+Y up, +X right, right-handed).
// Formats that don't record axes (and FBX files that already are Y-up/X-right) give identity.
glm::mat4 axisConversion(const aiScene* scene) {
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

}  // namespace

Model::Model(const std::string& filePath) {
    overallPath = (std::filesystem::path(filePath).parent_path() / "").string();

    Assimp::Importer importer;
    // FlipUVs: FBX/OBJ put v=0 at the bottom, Vulkan samples image row 0 (the top of the file) at v=0.
    // SortByPType: splits mixed meshes, so each mesh holds one primitive type.
    unsigned int flags = aiProcess_Triangulate | aiProcess_GenNormals | aiProcess_JoinIdenticalVertices |
                         aiProcess_SortByPType | aiProcess_FlipUVs;
    const aiScene* scene = importer.ReadFile(filePath, flags);

    if (scene == nullptr) {
        std::cerr << "Failed to load model " << filePath << '\n';
        std::cerr << importer.GetErrorString() << '\n';
        return;
    }
    std::string extension = std::filesystem::path(filePath).extension().string();
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    const bool fbx = extension == ".fbx";
    const bool gltf = extension == ".gltf" || extension == ".glb";
    const auto meshIndices = populateMeshBuffer(scene, gltf);
    if (fbx) {
        // Assimp leaves FBX coordinates in file units; UnitScaleFactor is centimeters per unit.
        float centimetersPerUnit = 1.f;
        if (scene->mMetaData) scene->mMetaData->Get("UnitScaleFactor", centimetersPerUnit);
        unitsPerMeter = 100.f / centimetersPerUnit;
    } else {
        unitsPerMeter = 1.f;
    }
    const auto lightNodes = populateNodes(scene, meshIndices, fbx);
    populateLights(scene, lightNodes, fbx);
    populateTextures(scene, gltf);
    loaded = true;
}

std::vector<std::optional<uint32_t>> Model::populateMeshBuffer(const aiScene* scene, bool gltf) {
    // The renderer draws triangles only. Assimp's own removal (AI_CONFIG_PP_SBP_REMOVE) fails the whole file,
    // lights included, when no mesh survives it.
    std::vector<std::optional<uint32_t>> meshIndices(scene->mNumMeshes);
    std::vector<const aiMesh*> triangleMeshes;
    for (unsigned int i = 0; i < scene->mNumMeshes; i++) {
        if (!(scene->mMeshes[i]->mPrimitiveTypes & aiPrimitiveType_TRIANGLE)) continue;
        meshIndices[i] = static_cast<uint32_t>(triangleMeshes.size());
        triangleMeshes.push_back(scene->mMeshes[i]);
    }

    meshes.resize(triangleMeshes.size());
    std::vector<unsigned int> ids(triangleMeshes.size());
    std::iota(ids.begin(), ids.end(), 0u);

    std::for_each(std::execution::par, ids.begin(), ids.end(), [&](unsigned int id) {
        const aiMesh* mesh = triangleMeshes[id];
        Mesh& newMesh = meshes[id];
        newMesh.materialIndex = mesh->mMaterialIndex;
        newMesh.name = mesh->mName.C_Str();
        newMesh.vertices.resize(mesh->mNumVertices);
        newMesh.indices.resize(mesh->mNumFaces * 3);
        glm::vec3 minpos(0.f), maxpos(0.f);
        for (unsigned int v = 0; v < mesh->mNumVertices; v++) {
            Vertex vertex;
            vertex.position.x = mesh->mVertices[v].x;
            vertex.position.y = mesh->mVertices[v].y;
            vertex.position.z = mesh->mVertices[v].z;
            if (mesh->mNormals) {
                vertex.normal.x = mesh->mNormals[v].x;
                vertex.normal.y = mesh->mNormals[v].y;
                vertex.normal.z = mesh->mNormals[v].z;
            } else {
                vertex.normal = glm::vec3(0.f, 1.f, 0.f);
            }
            if (mesh->mTextureCoords[0]) {
                vertex.uv_x = mesh->mTextureCoords[0][v].x;
                vertex.uv_y = mesh->mTextureCoords[0][v].y;
            } else {
                vertex.uv_x = 0.f;
                vertex.uv_y = 0.f;
            }
            // glTF only: vertex colors in other formats often hold masks or other data.
            vertex.color = glm::vec4(1.f);
            if (gltf && mesh->mColors[0]) {
                const aiColor4D& color = mesh->mColors[0][v];
                vertex.color = glm::vec4(color.r, color.g, color.b, color.a);
            }

            if (v == 0) {
                minpos = maxpos = vertex.position;
            } else {
                minpos = glm::min(minpos, vertex.position);
                maxpos = glm::max(maxpos, vertex.position);
            }
            newMesh.vertices[v] = vertex;
        }
        newMesh.boundsMin = minpos;
        newMesh.boundsMax = maxpos;

        for (unsigned int f = 0; f < mesh->mNumFaces; f++) {
            const aiFace& face = mesh->mFaces[f];
            for (unsigned int j = 0; j < face.mNumIndices; j++) {
                newMesh.indices[f * 3 + j] = face.mIndices[j];
            }
        }
    });
    return meshIndices;
}

Model::LightNodes Model::populateNodes(const aiScene* scene, const std::vector<std::optional<uint32_t>>& meshIndices,
                                       bool fbx) {
    LightNodes lightNodes;
    if (!scene->mRootNode) return lightNodes;

    for (unsigned int i = 0; i < scene->mNumLights; i++) lightNodes[scene->mLights[i]->mName.C_Str()];

    // An explicit stack: files can nest deeper than the thread's stack allows.
    struct Pending {
        const aiNode* node;
        int32_t parent;
        glm::mat4 carried;  // transforms of folded FBX helper nodes above this one
        int32_t visited;    // index of the emitted node once its children are done, else -1
    };
    // Assimp rotates the root of a Z-up (or otherwise turned) FBX itself, but only when the file has meshes.
    const glm::mat4 rootConversion = scene->mNumMeshes == 0 ? axisConversion(scene) : glm::mat4(1.f);
    std::vector<Pending> stack;
    stack.push_back({scene->mRootNode, -1, rootConversion, -1});
    std::vector<uint32_t> parts;

    while (!stack.empty()) {
        const Pending pending = stack.back();
        stack.pop_back();
        const aiNode* node = pending.node;
        const std::string name = node->mName.C_Str();

        if (pending.visited >= 0) {
            if (const auto found = lightNodes.find(name); found != lightNodes.end())
                found->second.push_back(pending.visited);
            continue;
        }

        const glm::mat4 local = pending.carried * toGlm(node->mTransformation);
        // Assimp splits an FBX pivot chain into helper nodes; fold each into the next real node.
        if (fbx && node->mNumMeshes == 0 && node->mNumChildren > 0 && name.find("_$AssimpFbx$_") != std::string::npos) {
            for (unsigned int i = node->mNumChildren; i-- > 0;) {
                stack.push_back({node->mChildren[i], pending.parent, local, -1});
            }
            continue;
        }

        const int32_t index = static_cast<int32_t>(nodes.size());
        const glm::mat4 world = pending.parent < 0 ? local : nodes[pending.parent].world * local;
        nodes.push_back({name, pending.parent, -1, local, world});

        parts.clear();
        for (unsigned int i = 0; i < node->mNumMeshes; i++) {
            if (const auto meshIndex = meshIndices[node->mMeshes[i]]) parts.push_back(*meshIndex);
        }
        if (parts.size() == 1) {
            nodes[index].mesh = static_cast<int32_t>(parts.front());
        } else {
            // One child per part, so each can still be selected and moved.
            for (size_t i = 0; i < parts.size(); i++) {
                const std::string& meshName = meshes[parts[i]].name;
                nodes.push_back({(meshName.empty() ? "part" : meshName) + " [" + std::to_string(i) + "]", index,
                                 static_cast<int32_t>(parts[i]), glm::mat4(1.f), world});
            }
        }

        stack.push_back({node, pending.parent, glm::mat4(1.f), index});
        for (unsigned int i = node->mNumChildren; i-- > 0;) {
            stack.push_back({node->mChildren[i], index, glm::mat4(1.f), -1});
        }
    }
    return lightNodes;
}

void Model::populateLights(const aiScene* scene, const LightNodes& lightNodes, bool fbx) {
    // Names may repeat: the k-th light of a name belongs to the k-th node of that name. Assimp adds FBX lights in this
    // order; for glTF, which lists lights by definition, it is the likely case only.
    std::unordered_map<std::string, size_t> lightCounts, seen;
    for (unsigned int i = 0; i < scene->mNumLights; i++) lightCounts[scene->mLights[i]->mName.C_Str()]++;

    for (unsigned int i = 0; i < scene->mNumLights; i++) {
        const aiLight* src = scene->mLights[i];
        const std::string name = src->mName.length ? src->mName.C_Str() : "light" + std::to_string(i);

        SceneLight light;
        light.name = name;
        switch (src->mType) {
            case aiLightSource_DIRECTIONAL:
                light.type = LightType::Directional;
                break;
            case aiLightSource_POINT:
                light.type = LightType::Point;
                break;
            case aiLightSource_SPOT:
                light.type = LightType::Spot;
                break;
            default:
                std::cerr << "Skipping light " << name << ": unsupported type\n";
                continue;
        }

        const std::string key = src->mName.C_Str();
        const size_t ordinal = seen[key]++;
        const auto it = lightNodes.find(key);
        if (it == lightNodes.end() || it->second.empty()) {
            std::cerr << "Skipping light " << name << ": no node\n";
            continue;
        }
        const std::vector<int32_t>& candidates = it->second;
        if (candidates.size() != lightCounts[key]) {
            std::cerr << "Light " << name << ": " << lightCounts[key] << " lights but " << candidates.size()
                      << " nodes of that name; using the first node\n";
            light.node = candidates.front();
        } else {
            light.node = candidates[ordinal];
        }

        light.position = glm::vec3(src->mPosition.x, src->mPosition.y, src->mPosition.z);
        const glm::vec3 direction(src->mDirection.x, src->mDirection.y, src->mDirection.z);
        light.direction = glm::length(direction) < 1e-6f ? glm::vec3(0.f, -1.f, 0.f) : glm::normalize(direction);

        const glm::vec3 rgb(src->mColorDiffuse.r, src->mColorDiffuse.g, src->mColorDiffuse.b);
        const float intensity = std::max({rgb.r, rgb.g, rgb.b});
        if (intensity <= 0.f) continue;
        light.intensity = intensity;
        light.color = rgb / intensity;

        if (light.type == LightType::Spot) {
            // FBX cone angles are full angles; glTF's are already half angles.
            const float coneScale = fbx ? 0.5f : 1.f;
            const float halfPi = 1.57079632679f;
            const float outer = std::clamp(src->mAngleOuterCone * coneScale, 1e-3f, halfPi - 1e-3f);
            light.outerConeAngle = outer;
            light.innerConeAngle = std::clamp(src->mAngleInnerCone * coneScale, 0.f, outer);
        }
        lights.push_back(std::move(light));
    }
}

static SamplerDesc gltfSampler(const aiMaterial& material, aiTextureType type, unsigned int slot) {
    SamplerDesc sampler;
    auto addressMode = [](int mode) {
        switch (mode) {
            case aiTextureMapMode_Clamp:
                return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            case aiTextureMapMode_Mirror:
                return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            default:
                return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        }
    };
    int value = 0;
    if (material.Get(AI_MATKEY_MAPPINGMODE_U(type, slot), value) == aiReturn_SUCCESS)
        sampler.addressU = addressMode(value);
    if (material.Get(AI_MATKEY_MAPPINGMODE_V(type, slot), value) == aiReturn_SUCCESS)
        sampler.addressV = addressMode(value);

    // Assimp passes the filters through as the OpenGL values that glTF stores.
    constexpr int nearest = 9728, nearestMipNearest = 9984, linearMipNearest = 9985, nearestMipLinear = 9986;
    if (material.Get(AI_MATKEY_GLTF_MAPPINGFILTER_MAG(type, slot), value) == aiReturn_SUCCESS && value == nearest) {
        sampler.magFilter = VK_FILTER_NEAREST;
    }
    if (material.Get(AI_MATKEY_GLTF_MAPPINGFILTER_MIN(type, slot), value) == aiReturn_SUCCESS) {
        if (value == nearest || value == nearestMipNearest || value == nearestMipLinear)
            sampler.minFilter = VK_FILTER_NEAREST;
        if (value == nearestMipNearest || value == linearMipNearest)
            sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        if (value < nearestMipNearest) {
            sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sampler.mipmapped = false;
        }
    }
    return sampler;
}

void Model::populateTextures(const aiScene* scene, bool gltf) {
    materialInfo.reserve(scene->mNumMaterials);

    // FBX "NormalMap" lands in NORMALS, "Bump" in HEIGHT; both are used as the normal map slot.
    std::vector<std::pair<aiTextureType, std::string>> textureTypes = {
        {aiTextureType_DIFFUSE, "texture_diffuse"},      {aiTextureType_SPECULAR, "texture_specular"},
        {aiTextureType_NORMALS, "texture_normal"},       {aiTextureType_HEIGHT, "texture_normal"},
        {aiTextureType_AMBIENT, "texture_height"},       {aiTextureType_LIGHTMAP, "texture_ao"},
        {aiTextureType_METALNESS, "texture_metallic"},   {aiTextureType_DIFFUSE_ROUGHNESS, "texture_roughness"},
        {aiTextureType_AMBIENT_OCCLUSION, "texture_ao"}, {aiTextureType_EMISSIVE, "texture_emissive"}};
    // Assimp also lists a glTF packed metal/roughness map as metalness and roughness, and puts specular extension maps
    // in SPECULAR. Only the packed map belongs in the metal/roughness slot.
    if (gltf) {
        textureTypes = {{aiTextureType_DIFFUSE, "texture_diffuse"},
                        {aiTextureType_UNKNOWN, "texture_specular"},
                        {aiTextureType_NORMALS, "texture_normal"},
                        {aiTextureType_LIGHTMAP, "texture_ao"},
                        {aiTextureType_EMISSIVE, "texture_emissive"}};
    }

    for (unsigned int i = 0; i < scene->mNumMaterials; i++) {
        aiMaterial* material = scene->mMaterials[i];
        MaterialInfo info;
        info.name = material->GetName().C_Str();
        info.gltf = gltf;
        if (gltf) {
            material->Get(AI_MATKEY_GLTF_TEXTURE_SCALE(aiTextureType_NORMALS, 0), info.normalScale);
            // AI_MATKEY_GLTF_TEXTURE_STRENGTH names "$tex.strength", but Assimp's glTF importer writes this key.
            material->Get("$tex.file.strength", aiTextureType_LIGHTMAP, 0, info.occlusionStrength);
            aiString alphaMode;
            if (material->Get(AI_MATKEY_GLTF_ALPHAMODE, alphaMode) == aiReturn_SUCCESS) {
                const std::string_view mode = alphaMode.C_Str();
                info.alphaMode = mode == "BLEND"  ? AlphaMode::Blend
                                 : mode == "MASK" ? AlphaMode::Mask
                                                  : AlphaMode::Opaque;
            }
            material->Get(AI_MATKEY_GLTF_ALPHACUTOFF, info.alphaCutoff);
            int twoSided = 0;
            material->Get(AI_MATKEY_TWOSIDED, twoSided);
            info.twoSided = twoSided != 0;
        }
        // Specular-glossiness materials also report metal/roughness factors, but they are only the glTF defaults.
        float glossiness = 0.f;
        if (gltf && material->Get(AI_MATKEY_GLOSSINESS_FACTOR, glossiness) != aiReturn_SUCCESS) {
            MetalRoughFactors factors;
            aiColor4D baseColor(1.f, 1.f, 1.f, 1.f);
            material->Get(AI_MATKEY_BASE_COLOR, baseColor);
            factors.baseColor = glm::vec4(baseColor.r, baseColor.g, baseColor.b, baseColor.a);
            material->Get(AI_MATKEY_METALLIC_FACTOR, factors.metallic);
            material->Get(AI_MATKEY_ROUGHNESS_FACTOR, factors.roughness);
            info.metalRough = factors;
        }
        // Emissive intensity is applied to glTF only: the FBX importer may already fold it into the color.
        aiColor3D emissive(0.f, 0.f, 0.f);
        if (material->Get(AI_MATKEY_COLOR_EMISSIVE, emissive) == aiReturn_SUCCESS) {
            info.emissive = glm::max(glm::vec3(emissive.r, emissive.g, emissive.b), glm::vec3(0.f));
        }
        float emissiveStrength = 1.f;
        if (gltf && material->Get(AI_MATKEY_EMISSIVE_INTENSITY, emissiveStrength) == aiReturn_SUCCESS) {
            info.emissive *= std::max(emissiveStrength, 0.f);
        }
        for (auto& [assimpType, typeName] : textureTypes) {
            auto indices = loadMaterialTextures(scene, material, assimpType);
            for (uint32_t slot = 0; slot < indices.size(); slot++) {
                info.textureIndices.push_back(indices[slot]);
                info.textureFileTypes.push_back(typeName);
                info.textureSamplers.push_back(gltf ? gltfSampler(*material, assimpType, slot) : SamplerDesc{});
            }
        }

        materialInfo.push_back(std::move(info));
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

std::vector<uint32_t> Model::loadMaterialTextures(const aiScene* scene, const aiMaterial* material,
                                                  aiTextureType type) {
    std::vector<uint32_t> indicesOut;

    auto numTextures = material->GetTextureCount(type);
    indicesOut.reserve(numTextures);
    for (unsigned int i = 0; i < numTextures; i++) {
        aiString str;
        material->GetTexture(type, i, &str);

        const aiTexture* embeddedTexture = scene->GetEmbeddedTexture(str.C_Str());
        const std::string finalPath = embeddedTexture ? overallPath + str.C_Str() : resolveTexturePath(str.C_Str());
        auto found = textureIndexByPath.find(finalPath);
        if (found != textureIndexByPath.end()) {
            indicesOut.push_back(found->second);
            continue;
        }

        TextureRef ref;
        ref.path = finalPath;
        if (embeddedTexture && embeddedTexture->mHeight == 0) {
            // compressed image, mWidth is its size in bytes
            const auto* bytes = reinterpret_cast<const unsigned char*>(embeddedTexture->pcData);
            ref.encoded.assign(bytes, bytes + embeddedTexture->mWidth);
        } else if (embeddedTexture) {
            // raw texels, converted to RGBA
            const size_t texelCount = static_cast<size_t>(embeddedTexture->mWidth) * embeddedTexture->mHeight;
            ref.rgba.resize(texelCount * 4);
            for (size_t t = 0; t < texelCount; t++) {
                const aiTexel& texel = embeddedTexture->pcData[t];
                ref.rgba[t * 4 + 0] = texel.r;
                ref.rgba[t * 4 + 1] = texel.g;
                ref.rgba[t * 4 + 2] = texel.b;
                ref.rgba[t * 4 + 3] = texel.a;
            }
            ref.width = embeddedTexture->mWidth;
            ref.height = embeddedTexture->mHeight;
        }

        const uint32_t index = static_cast<uint32_t>(textures.size());
        textures.push_back(std::move(ref));
        textureIndexByPath.emplace(finalPath, index);
        indicesOut.push_back(index);
    }

    return indicesOut;
}
