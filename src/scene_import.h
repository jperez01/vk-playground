// CPU-only description of an imported scene; building it needs no Vulkan calls, so it is safe on worker threads.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <glm/glm.hpp>

#include "scene.h" // Bounds
#include <vk_types.h> // Vertex, GPUGLTFMaterial

enum class TextureRole : uint8_t { Color, MetalRough, Normal, Emissive, Scalar }; // picks the placeholder and the failure fallback

struct TextureRequest {
    std::string key;                     // key in LoadedScene::images; the resolved file path
    std::string filePath;                // file to read; empty when `encoded` or `rgba` holds the data
    std::vector<unsigned char> encoded;  // embedded compressed image (PNG/JPG...) bytes
    std::vector<unsigned char> rgba;     // embedded raw texels converted to RGBA8
    uint32_t rgbaWidth { 0 }, rgbaHeight { 0 };
    TextureRole role { TextureRole::Color };
    bool srgb { false };                 // true only for Color and Emissive
};

// How a material samples one texture. The defaults are those of the engine's default linear sampler.
struct SamplerDesc {
    VkSamplerAddressMode addressU { VK_SAMPLER_ADDRESS_MODE_REPEAT };
    VkSamplerAddressMode addressV { VK_SAMPLER_ADDRESS_MODE_REPEAT };
    VkFilter magFilter { VK_FILTER_LINEAR };
    VkFilter minFilter { VK_FILTER_LINEAR };
    VkSamplerMipmapMode mipmapMode { VK_SAMPLER_MIPMAP_MODE_LINEAR };
    bool mipmapped { true }; // false reads the top level only

    auto operator<=>(const SamplerDesc&) const = default;
};

struct MaterialTexture {
    int index { -1 }; // into SceneImport::textures, -1 = none
    SamplerDesc sampler;
};

struct MaterialImport {
    std::string name;                    // may be empty or repeat
    GPUGLTFMaterial constants {};        // factors + flags; the *TexID fields are filled at registration
    MaterialTexture colorTexture;
    MaterialTexture metalRoughTexture;
    MaterialTexture normalTexture;
    MaterialTexture emissiveTexture;
    MaterialTexture metallicTexture;
    MaterialTexture roughnessTexture;
    MaterialTexture aoTexture;
};

struct SurfaceImport {
    uint32_t startIndex;
    uint32_t count;
    Bounds bounds;
    uint32_t material;
};
struct MeshImport {
    std::string name;
    std::vector<SurfaceImport> surfaces;
};
struct NodeImport {
    std::string name;            // may be empty or repeat
    int32_t parent { -1 };       // index into SceneImport::nodes, always lower than this node's; -1 = the root
    int32_t mesh { -1 };         // index into SceneImport::meshes; -1 = no geometry
    glm::mat4 local { 1.f };     // relative to the parent
    glm::mat4 world { 1.f };     // parent's world * local
};

struct SceneImport {
    std::vector<Vertex> vertices;          // all meshes share one vertex buffer and one index buffer
    std::vector<uint32_t> indices;         // already offset by each mesh's first vertex
    std::vector<MeshImport> meshes;
    std::vector<NodeImport> nodes;         // the file's tree
    std::vector<MaterialImport> materials; // never empty: one default material is appended if the file has none
    std::vector<TextureRequest> textures;  // only textures some material binds
    std::vector<SceneLight> lights;
    float unitsPerMeter { 1.f };
};
