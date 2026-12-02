#include "stb_image.h"
#include <iostream>
#include <unordered_set>
#include <vk_loader.h>

#include "vk_engine.h"
#include "model/model.h"
#include "upload_batch.h"
#include "vk_initializers.h"
#include "vk_types.h"
#include <glm/gtx/quaternion.hpp>

#include <fastgltf/glm_element_traits.hpp>
#include <fastgltf/parser.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/util.hpp>

#include <vk_resources.h>

// Returns name if unused in the map, otherwise name + "#" + index, so unnamed or duplicate glTF names don't collide.
template <typename Map>
std::string uniqueKey(const Map& map, std::string_view name, size_t index)
{
    std::string key(name.empty() ? "unnamed" : name);
    if (map.contains(key)) {
        key += "#" + std::to_string(index);
    }
    return key;
}

std::optional<AllocatedImage> loadImage(VulkanEngine* engine, fastgltf::Asset& asset, fastgltf::Image& image, UploadBatch& batch, VkFormat format)
{
    AllocatedImage newImage {};

    int width, height, nrChannels;

    std::visit(
        fastgltf::visitor {
            [](auto& arg) {},
            [&](fastgltf::sources::URI& filePath) {
                assert(filePath.fileByteOffset == 0); // We don't support offsets with stbi.
                assert(filePath.uri.isLocalPath()); // We're only capable of loading
                                                    // local files.

                const std::string path(filePath.uri.path().begin(),
                    filePath.uri.path().end()); // Thanks C++.
                unsigned char* data = stbi_load(path.c_str(), &width, &height, &nrChannels, 4);
                if (data) {
                    VkExtent3D imagesize;
                    imagesize.width = width;
                    imagesize.height = height;
                    imagesize.depth = 1;

                    newImage = batch.uploadImage(data, imagesize, format, VK_IMAGE_USAGE_SAMPLED_BIT,true);

                    stbi_image_free(data);
                }
            },
            [&](fastgltf::sources::Vector& vector) {
                unsigned char* data = stbi_load_from_memory(vector.bytes.data(), static_cast<int>(vector.bytes.size()),
                    &width, &height, &nrChannels, 4);
                if (data) {
                    VkExtent3D imagesize;
                    imagesize.width = width;
                    imagesize.height = height;
                    imagesize.depth = 1;

                    newImage = batch.uploadImage(data, imagesize, format, VK_IMAGE_USAGE_SAMPLED_BIT,true);

                    stbi_image_free(data);
                }
            },
            [&](fastgltf::sources::BufferView& view) {
                auto& bufferView = asset.bufferViews[view.bufferViewIndex];
                auto& buffer = asset.buffers[bufferView.bufferIndex];

                std::visit(fastgltf::visitor { // We only care about VectorWithMime here, because we
                                               // specify LoadExternalBuffers, meaning all buffers
                                               // are already loaded into a vector.
                               [](auto& arg) {},
                               [&](fastgltf::sources::Vector& vector) {
                                   unsigned char* data = stbi_load_from_memory(vector.bytes.data() + bufferView.byteOffset,
                                       static_cast<int>(bufferView.byteLength),
                                       &width, &height, &nrChannels, 4);
                                   if (data) {
                                       VkExtent3D imagesize;
                                       imagesize.width = width;
                                       imagesize.height = height;
                                       imagesize.depth = 1;

                                       newImage = batch.uploadImage(data, imagesize, format,
                                           VK_IMAGE_USAGE_SAMPLED_BIT,true);

                                       stbi_image_free(data);
                                   }
                               } },
                    buffer.data);
            },
        },
        image.data);

    // if any of the attempts to load the data failed, we havent written the image
    // so handle is null
    if (newImage.image == VK_NULL_HANDLE) {
        return {};
    } else {
        return newImage;
    }
}
VkFilter extractFilter(fastgltf::Filter filter)
{
    switch (filter) {
    // nearest samplers
    case fastgltf::Filter::Nearest:
    case fastgltf::Filter::NearestMipMapNearest:
    case fastgltf::Filter::NearestMipMapLinear:
        return VK_FILTER_NEAREST;

    // linear samplers
    case fastgltf::Filter::Linear:
    case fastgltf::Filter::LinearMipMapNearest:
    case fastgltf::Filter::LinearMipMapLinear:
    default:
        return VK_FILTER_LINEAR;
    }
}

VkSamplerMipmapMode extractMipmapMode(fastgltf::Filter filter)
{
    switch (filter) {
    case fastgltf::Filter::NearestMipMapNearest:
    case fastgltf::Filter::LinearMipMapNearest:
        return VK_SAMPLER_MIPMAP_MODE_NEAREST;

    case fastgltf::Filter::NearestMipMapLinear:
    case fastgltf::Filter::LinearMipMapLinear:
    default:
        return VK_SAMPLER_MIPMAP_MODE_LINEAR;
    }
}

std::optional<std::shared_ptr<LoadedScene>> loadGltf(VulkanEngine* engine, std::string_view filePath)
{
    fmt::print("Loading GLTF: {}", filePath);

    std::shared_ptr<LoadedScene> scene = std::make_shared<LoadedScene>();
    scene->owner = engine;
    LoadedScene& file = *scene.get();

    fastgltf::Parser parser {};

    constexpr auto gltfOptions = fastgltf::Options::DontRequireValidAssetMember | fastgltf::Options::AllowDouble | fastgltf::Options::LoadGLBBuffers | fastgltf::Options::LoadExternalBuffers;
    // fastgltf::Options::LoadExternalImages;

    fastgltf::GltfDataBuffer data;
    data.loadFromFile(filePath);

    fastgltf::Asset gltf;

    std::filesystem::path path = filePath;

    auto type = fastgltf::determineGltfFileType(&data);
    if (type == fastgltf::GltfType::glTF) {
        auto load = parser.loadGLTF(&data, path.parent_path(), gltfOptions);
        if (load) {
            gltf = std::move(load.get());
        } else {
            std::cerr << "Failed to load glTF: " << fastgltf::to_underlying(load.error()) << std::endl;
            return {};
        }
    } else if (type == fastgltf::GltfType::GLB) {
        auto load = parser.loadBinaryGLTF(&data, path.parent_path(), gltfOptions);
        if (load) {
            gltf = std::move(load.get());
        } else {
            std::cerr << "Failed to load glTF: " << fastgltf::to_underlying(load.error()) << std::endl;
            return {};
        }
    } else {
        std::cerr << "Failed to determine glTF container" << std::endl;
        return {};
    }

    UploadBatch batch(engine->uploadContext);

    // we can stimate the descriptors we will need accurately

    // load samplers
    for (fastgltf::Sampler& sampler : gltf.samplers) {

        VkSamplerCreateInfo sampl = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .pNext = nullptr};
        sampl.maxLod = VK_LOD_CLAMP_NONE;
        sampl.minLod = 0;

        sampl.magFilter = extractFilter(sampler.magFilter.value_or(fastgltf::Filter::Linear));
        sampl.minFilter = extractFilter(sampler.minFilter.value_or(fastgltf::Filter::LinearMipMapLinear));

        sampl.mipmapMode= extractMipmapMode(sampler.minFilter.value_or(fastgltf::Filter::LinearMipMapLinear));

        vkutil::applyAnisotropy(sampl, engine->maxSamplerAnisotropy);

        VkSampler newSampler;
        VK_CHECK(vkCreateSampler(engine->device, &sampl, nullptr, &newSampler));

        file.samplers.push_back(newSampler);
    }
    // temporal arrays for all the objects to use while creating the GLTF data
    std::vector<std::shared_ptr<MeshAsset>> meshes;
    std::vector<std::shared_ptr<Node>> nodes;
    std::vector<AllocatedImage*> images;
    std::vector<std::shared_ptr<GLTFMaterial>> materials;

    // load all textures
    std::unordered_set<size_t> srgbImages;
    for (fastgltf::Material& mat : gltf.materials) {
        if (mat.pbrData.baseColorTexture.has_value()) {
            auto imageIndex = gltf.textures[mat.pbrData.baseColorTexture->textureIndex].imageIndex;
            if (imageIndex.has_value()) srgbImages.insert(imageIndex.value());
        }
        if (mat.emissiveTexture.has_value()) {
            auto imageIndex = gltf.textures[mat.emissiveTexture->textureIndex].imageIndex;
            if (imageIndex.has_value()) srgbImages.insert(imageIndex.value());
        }
    }

    for (size_t imageIdx = 0; imageIdx < gltf.images.size(); imageIdx++) {
        fastgltf::Image& image = gltf.images[imageIdx];
        VkFormat format = srgbImages.contains(imageIdx) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
        std::optional<AllocatedImage> img = loadImage(engine, gltf, image, batch, format);

        if (img.has_value()) {
            std::string key = uniqueKey(file.images, image.name, imageIdx);
            images.push_back(&(file.images[key] = std::move(*img)));
        } else {
            // we failed to load, so lets give the slot a default white texture to not
            // completely break loading
            images.push_back(&engine->errorCheckerboardImage);
            std::cout << "gltf failed to load texture " << image.name << std::endl;
        }
    }

    // create buffer to hold the material data
    file.materialDataBuffer = vkutil::createBuffer(engine->allocator, sizeof(GPUGLTFMaterial) * (gltf.materials.size() + 1),
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);

    VkBufferDeviceAddressInfo deviceAddressInfo{ .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = file.materialDataBuffer.buffer };
    VkDeviceAddress materialBufferAddress = vkGetBufferDeviceAddress(engine->device, &deviceAddressInfo);

    int data_index = 0;
    GPUGLTFMaterial* sceneMaterialConstants = (GPUGLTFMaterial*)file.materialDataBuffer.info.pMappedData;
    //
    for (fastgltf::Material& mat : gltf.materials) {
        std::shared_ptr<GLTFMaterial> newMat = std::make_shared<GLTFMaterial>();
        materials.push_back(newMat);
        file.materials[uniqueKey(file.materials, mat.name, materials.size() - 1)] = newMat;

        GPUGLTFMaterial constants{};
        constants.normalTexID = -1;
        constants.colorFactors.x = mat.pbrData.baseColorFactor[0];
        constants.colorFactors.y = mat.pbrData.baseColorFactor[1];
        constants.colorFactors.z = mat.pbrData.baseColorFactor[2];
        constants.colorFactors.w = mat.pbrData.baseColorFactor[3];

        constants.metal_rough_factors.x = mat.pbrData.metallicFactor;
        constants.metal_rough_factors.y = mat.pbrData.roughnessFactor;

        MaterialPass passType = MaterialPass::MainColor;
        if (mat.alphaMode == fastgltf::AlphaMode::Blend) {
            passType = MaterialPass::Transparent;
        }

        // grab textures from gltf file
        if (mat.pbrData.baseColorTexture.has_value()) {
            size_t img = gltf.textures[mat.pbrData.baseColorTexture.value().textureIndex].imageIndex.value();
            auto samplerIndex = gltf.textures[mat.pbrData.baseColorTexture.value().textureIndex].samplerIndex;
            VkSampler sampler = samplerIndex.has_value() ? file.samplers[*samplerIndex] : engine->defaultSamplerLinear;

            constants.colorTexID = engine->addGlobalTexture(images[img]->imageView, sampler);
        } else {
            constants.colorTexID = engine->addGlobalTexture(engine->whiteImage.imageView, engine->defaultSamplerLinear);
        }

        if (mat.pbrData.metallicRoughnessTexture.has_value()) {
            size_t img = gltf.textures[mat.pbrData.metallicRoughnessTexture.value().textureIndex].imageIndex.value();
            auto samplerIndex = gltf.textures[mat.pbrData.metallicRoughnessTexture.value().textureIndex].samplerIndex;
            VkSampler sampler = samplerIndex.has_value() ? file.samplers[*samplerIndex] : engine->defaultSamplerLinear;

            constants.metalRoughTexID = engine->addGlobalTexture(images[img]->imageView, sampler);
        } else {
            constants.metalRoughTexID = engine->addGlobalTexture(engine->whiteImage.imageView, engine->defaultSamplerLinear);
        }

        // write material parameters to buffer
        sceneMaterialConstants[data_index] = constants;

        // build material instance
        newMat->data.passType = passType;
        newMat->data.pipeline = (passType == MaterialPass::Transparent) ? &engine->meshPipelines.transparentPipeline : &engine->meshPipelines.opaquePipeline;
        newMat->data.materialBuffer = materialBufferAddress + (data_index * sizeof(GPUGLTFMaterial));

        data_index++;
    }

    // primitives without a material use the glTF default material
    {
        std::shared_ptr<GLTFMaterial> defaultMat = std::make_shared<GLTFMaterial>();
        materials.push_back(defaultMat);
        file.materials[uniqueKey(file.materials, "default", materials.size() - 1)] = defaultMat;

        GPUGLTFMaterial constants{};
        constants.normalTexID = -1;
        constants.colorFactors = glm::vec4(1.f);
        constants.metal_rough_factors = glm::vec4(1.f, 1.f, 0.f, 0.f);
        constants.colorTexID = engine->addGlobalTexture(engine->whiteImage.imageView, engine->defaultSamplerLinear);
        constants.metalRoughTexID = engine->addGlobalTexture(engine->whiteImage.imageView, engine->defaultSamplerLinear);
        sceneMaterialConstants[data_index] = constants;

        defaultMat->data.passType = MaterialPass::MainColor;
        defaultMat->data.pipeline = &engine->meshPipelines.opaquePipeline;
        defaultMat->data.materialBuffer = materialBufferAddress + (data_index * sizeof(GPUGLTFMaterial));
    }
    VK_CHECK(vmaFlushAllocation(engine->allocator, file.materialDataBuffer.allocation, 0, VK_WHOLE_SIZE));

    // all meshes in the file share one vertex buffer and one index buffer
    std::vector<uint32_t> indices;
    std::vector<Vertex> vertices;

    for (fastgltf::Mesh& mesh : gltf.meshes) {
        std::shared_ptr<MeshAsset> newmesh = std::make_shared<MeshAsset>();
        meshes.push_back(newmesh);
        file.meshes[uniqueKey(file.meshes, mesh.name, meshes.size() - 1)] = newmesh;
        newmesh->name = mesh.name;

        for (auto&& p : mesh.primitives) {
            GeoSurface newSurface;
            newSurface.startIndex = (uint32_t)indices.size();
            newSurface.count = (uint32_t)gltf.accessors[p.indicesAccessor.value()].count;

            size_t initial_vtx = vertices.size();

            // load indexes
            {
                fastgltf::Accessor& indexaccessor = gltf.accessors[p.indicesAccessor.value()];
                indices.reserve(indices.size() + indexaccessor.count);

                fastgltf::iterateAccessor<std::uint32_t>(gltf, indexaccessor,
                    [&](std::uint32_t idx) {
                        indices.push_back(idx + initial_vtx);
                    });
            }

            // load vertex positions
            {
                fastgltf::Accessor& posAccessor = gltf.accessors[p.findAttribute("POSITION")->second];
                vertices.resize(vertices.size() + posAccessor.count);

                fastgltf::iterateAccessorWithIndex<glm::vec3>(gltf, posAccessor,
                    [&](glm::vec3 v, size_t index) {
                        Vertex newvtx;
                        newvtx.position = v;
                        newvtx.normal = { 1, 0, 0 };
                        newvtx.color = glm::vec4 { 1.f };
                        newvtx.uv_x = 0;
                        newvtx.uv_y = 0;
                        vertices[initial_vtx + index] = newvtx;
                    });
            }

            // load vertex normals
            auto normals = p.findAttribute("NORMAL");
            if (normals != p.attributes.end()) {

                fastgltf::iterateAccessorWithIndex<glm::vec3>(gltf, gltf.accessors[(*normals).second],
                    [&](glm::vec3 v, size_t index) {
                        vertices[initial_vtx + index].normal = v;
                    });
            }

            // load UVs
            auto uv = p.findAttribute("TEXCOORD_0");
            if (uv != p.attributes.end()) {

                fastgltf::iterateAccessorWithIndex<glm::vec2>(gltf, gltf.accessors[(*uv).second],
                    [&](glm::vec2 v, size_t index) {
                        vertices[initial_vtx + index].uv_x = v.x;
                        vertices[initial_vtx + index].uv_y = v.y;
                    });
            }

            // load vertex colors
            auto colors = p.findAttribute("COLOR_0");
            if (colors != p.attributes.end()) {

                fastgltf::iterateAccessorWithIndex<glm::vec4>(gltf, gltf.accessors[(*colors).second],
                    [&](glm::vec4 v, size_t index) {
                        vertices[initial_vtx + index].color = v;
                    });
            }

            if (p.materialIndex.has_value()) {
                newSurface.material = materials[p.materialIndex.value()];
            } else {
                newSurface.material = materials[gltf.materials.size()];
            }

            glm::vec3 minpos = vertices[initial_vtx].position;
            glm::vec3 maxpos = vertices[initial_vtx].position;
            for (int i = initial_vtx; i < vertices.size(); i++) {
                minpos = glm::min(minpos, vertices[i].position);
                maxpos = glm::max(maxpos, vertices[i].position);
            }

            newSurface.bounds.origin = (maxpos + minpos) / 2.f;
            newSurface.bounds.extents = (maxpos - minpos) / 2.f;
            newSurface.bounds.sphereRadius = glm::length(newSurface.bounds.extents);
            newmesh->surfaces.push_back(newSurface);
        }

    }

    if (!vertices.empty()) {
        auto sharedBuffers = std::make_shared<GPUMeshBuffers>(batch.uploadMesh(indices, vertices));
        for (auto& m : meshes) {
            m->meshBuffers = sharedBuffers;
        }
    }
    // load all nodes and their meshes
    for (fastgltf::Node& node : gltf.nodes) {
        std::shared_ptr<Node> newNode;

        // find if the node has a mesh, and if it does hook it to the mesh pointer and allocate it with the meshnode class
        if (node.meshIndex.has_value()) {
            newNode = std::make_shared<MeshNode>();
            static_cast<MeshNode*>(newNode.get())->mesh = meshes[*node.meshIndex];
        } else {
            newNode = std::make_shared<Node>();
        }

        nodes.push_back(newNode);
        file.nodes[uniqueKey(file.nodes, node.name, nodes.size() - 1)] = newNode;

        std::visit(fastgltf::visitor { [&](fastgltf::Node::TransformMatrix matrix) {
                                          memcpy(&newNode->localTransform, matrix.data(), sizeof(matrix));
                                      },
                       [&](fastgltf::Node::TRS transform) {
                           glm::vec3 tl(transform.translation[0], transform.translation[1],
                               transform.translation[2]);
                           glm::quat rot(transform.rotation[3], transform.rotation[0], transform.rotation[1],
                               transform.rotation[2]);
                           glm::vec3 sc(transform.scale[0], transform.scale[1], transform.scale[2]);

                           glm::mat4 tm = glm::translate(glm::mat4(1.f), tl);
                           glm::mat4 rm = glm::toMat4(rot);
                           glm::mat4 sm = glm::scale(glm::mat4(1.f), sc);

                           newNode->localTransform = tm * rm * sm;
                       } },
            node.transform);
    }
    // run loop again to setup transform hierarchy
    for (int i = 0; i < gltf.nodes.size(); i++) {
        fastgltf::Node& node = gltf.nodes[i];
        std::shared_ptr<Node>& sceneNode = nodes[i];

        for (auto& c : node.children) {
            sceneNode->children.push_back(nodes[c]);
            nodes[c]->parent = sceneNode;
        }
    }

    // find the top nodes, with no parents
    for (auto& node : nodes) {
        if (node->parent.lock() == nullptr) {
            file.topNodes.push_back(node);
            node->refreshTransform(glm::mat4 { 1.f });
        }
    }
    batch.submitAndWait();

    return scene;
}

namespace {

constexpr size_t kMaxEmissiveLights = 192;     // leaves room for authored lights under MAX_SCENE_LIGHTS
constexpr float kEmissiveClusterMeters = 1.5f; // emissive surfaces closer than this merge into one light
constexpr float kEmissiveLightRangeMeters = 8.f;

// Turns emissive surfaces into point lights so they light their surroundings, not just themselves. Each surface's
// emission is its material's emissive color times the average emissive texel (read from the smallest DDS mip), times
// its world-space area; nearby surfaces are merged and only the strongest clusters are kept.
std::vector<SceneLight> generateEmissiveLights(const Model& model, const SceneImport& import)
{
    std::unordered_map<std::string, glm::vec3> textureAverages;
    std::vector<glm::vec3> materialRadiance(import.materials.size(), glm::vec3(0.f));
    for (size_t m = 0; m < import.materials.size(); m++) {
        const MaterialImport& material = import.materials[m];
        const glm::vec3 factor(material.constants.emissiveFactors);
        if (glm::max(factor.x, glm::max(factor.y, factor.z)) <= 0.f) continue;

        glm::vec3 average(1.f); // textures that cannot be read on the CPU count as white
        if (material.emissiveTexture >= 0) {
            const std::string& path = import.textures[material.emissiveTexture].filePath;
            auto cached = textureAverages.find(path);
            if (cached == textureAverages.end()) {
                const auto color = path.empty() ? std::nullopt : ddsAverageLinearColor(path);
                cached = textureAverages.emplace(path, color ? glm::vec3((*color)[0], (*color)[1], (*color)[2]) : glm::vec3(1.f)).first;
            }
            average = cached->second;
        }
        materialRadiance[m] = factor * average;
    }

    struct Cluster {
        glm::vec3 weightedPosition { 0.f };
        glm::vec3 power { 0.f }; // emitted intensity per color channel, in file (meter) units
        float weight { 0.f };
    };
    std::unordered_map<uint64_t, Cluster> clusters;
    const float unitsPerMeter = model.unitsPerMeter;
    const float cellSize = kEmissiveClusterMeters * unitsPerMeter;
    const float areaToSquareMeters = 1.f / (unitsPerMeter * unitsPerMeter);
    size_t emissiveSurfaces = 0;

    for (const InstanceImport& instance : import.instances) {
        for (const SurfaceImport& surface : import.meshes[instance.mesh].surfaces) {
            const glm::vec3 radiance = materialRadiance[surface.material];
            if (glm::max(radiance.x, glm::max(radiance.y, radiance.z)) <= 0.f) continue;

            double area = 0.0;
            glm::dvec3 centroid(0.0);
            for (uint32_t i = 0; i + 2 < surface.count; i += 3) {
                const glm::vec3 p0(instance.worldTransform * glm::vec4(import.vertices[import.indices[surface.startIndex + i]].position, 1.f));
                const glm::vec3 p1(instance.worldTransform * glm::vec4(import.vertices[import.indices[surface.startIndex + i + 1]].position, 1.f));
                const glm::vec3 p2(instance.worldTransform * glm::vec4(import.vertices[import.indices[surface.startIndex + i + 2]].position, 1.f));
                const double triangleArea = 0.5 * glm::length(glm::cross(p1 - p0, p2 - p0));
                area += triangleArea;
                centroid += triangleArea * glm::dvec3((p0 + p1 + p2) / 3.f);
            }
            if (area <= 0.0) continue;
            const glm::vec3 position(centroid / area);
            const glm::vec3 power = radiance * static_cast<float>(area) * areaToSquareMeters;
            const float weight = glm::max(power.x, glm::max(power.y, power.z));
            if (weight <= 1e-7f) continue;
            emissiveSurfaces++;

            const glm::ivec3 cell(glm::floor(position / cellSize));
            const uint64_t key = (uint64_t(cell.x) & 0x1FFFFF) | ((uint64_t(cell.y) & 0x1FFFFF) << 21) | ((uint64_t(cell.z) & 0x1FFFFF) << 42);
            Cluster& cluster = clusters[key];
            cluster.weightedPosition += position * weight;
            cluster.power += power;
            cluster.weight += weight;
        }
    }

    std::vector<Cluster> sorted;
    sorted.reserve(clusters.size());
    for (auto& [key, cluster] : clusters) sorted.push_back(cluster);
    std::sort(sorted.begin(), sorted.end(), [](const Cluster& a, const Cluster& b) { return a.weight > b.weight; });
    if (sorted.size() > kMaxEmissiveLights) sorted.resize(kMaxEmissiveLights);

    std::vector<SceneLight> lights;
    lights.reserve(sorted.size());
    for (size_t i = 0; i < sorted.size(); i++) {
        const Cluster& cluster = sorted[i];
        SceneLight light;
        light.name = "Emissive " + std::to_string(i);
        light.type = LightType::Point;
        light.position = cluster.weightedPosition / cluster.weight;
        light.intensity = glm::max(cluster.power.x, glm::max(cluster.power.y, cluster.power.z));
        light.color = cluster.power / light.intensity;
        light.range = kEmissiveLightRangeMeters;
        light.emissive = true;
        lights.push_back(std::move(light));
    }
    if (!lights.empty()) {
        std::cerr << "Generated " << lights.size() << " emissive lights from " << emissiveSurfaces << " emissive surfaces ("
            << clusters.size() << " clusters)\n";
    }
    return lights;
}

} // namespace

std::optional<SceneImport> importModel(const std::string& filePath)
{
    Model model(filePath);
    if (!model.loaded) return std::nullopt;

    SceneImport import;

    // Merge every mesh into one shared vertex/index buffer.
    size_t totalVertices = 0, totalIndices = 0;
    for (const Mesh& mesh : model.meshes) {
        totalVertices += mesh.vertices.size();
        totalIndices += mesh.indices.size();
    }
    import.vertices.reserve(totalVertices);
    import.indices.reserve(totalIndices);

    const size_t materialCount = std::max<size_t>(model.materialInfo.size(), 1);

    for (size_t i = 0; i < model.meshes.size(); i++) {
        Mesh& mesh = model.meshes[i];
        MeshImport meshImport;
        meshImport.name = mesh.name.empty() ? "mesh" + std::to_string(i) : mesh.name;

        SurfaceImport surface {};
        surface.startIndex = (uint32_t)import.indices.size();
        surface.count = (uint32_t)mesh.indices.size();
        surface.material = (uint32_t)std::min<size_t>(mesh.materialIndex, materialCount - 1);

        const uint32_t initialVertex = (uint32_t)import.vertices.size();
        for (uint32_t idx : mesh.indices) {
            import.indices.push_back(idx + initialVertex);
        }
        import.vertices.insert(import.vertices.end(), mesh.vertices.begin(), mesh.vertices.end());

        if (!mesh.vertices.empty()) {
            surface.bounds.origin = (mesh.boundsMax + mesh.boundsMin) / 2.f;
            surface.bounds.extents = (mesh.boundsMax - mesh.boundsMin) / 2.f;
            surface.bounds.sphereRadius = glm::length(surface.bounds.extents);
        } else {
            surface.bounds = Bounds { glm::vec3(0.f), 0.f, glm::vec3(0.f) };
        }

        meshImport.surfaces.push_back(surface);
        import.meshes.push_back(std::move(meshImport));

        // The per-mesh copies are no longer needed.
        mesh.vertices = {};
        mesh.indices = {};
    }

    // Only textures a material binds are requested; each once.
    std::unordered_map<uint32_t, int> requestIndexByTexture;
    auto bindTexture = [&](uint32_t textureIndex, TextureRole role) {
        auto found = requestIndexByTexture.find(textureIndex);
        if (found != requestIndexByTexture.end()) return found->second;
        TextureRef& ref = model.textures[textureIndex];
        TextureRequest request;
        request.key = ref.path;
        if (ref.encoded.empty() && ref.rgba.empty()) {
            request.filePath = ref.path;
        }
        request.encoded = std::move(ref.encoded);
        request.rgba = std::move(ref.rgba);
        request.rgbaWidth = ref.width;
        request.rgbaHeight = ref.height;
        request.role = role;
        request.srgb = role == TextureRole::Color || role == TextureRole::Emissive;
        const int requestIndex = (int)import.textures.size();
        import.textures.push_back(std::move(request));
        requestIndexByTexture.emplace(textureIndex, requestIndex);
        return requestIndex;
    };

    import.materials.resize(materialCount);
    for (size_t i = 0; i < model.materialInfo.size(); i++) {
        const MaterialInfo& info = model.materialInfo[i];
        MaterialImport& material = import.materials[i];
        int64_t metallicModelIndex = -1, roughnessModelIndex = -1;
        for (size_t t = 0; t < info.textureIndices.size(); t++) {
            const std::string& type = info.textureFileTypes[t];
            const uint32_t textureIndex = info.textureIndices[t];
            if (type == "texture_diffuse" && material.colorTexture < 0) {
                material.colorTexture = bindTexture(textureIndex, TextureRole::Color);
            } else if (type == "texture_specular" && material.metalRoughTexture < 0) {
                material.metalRoughTexture = bindTexture(textureIndex, TextureRole::MetalRough);
            } else if (type == "texture_normal" && material.normalTexture < 0) {
                material.normalTexture = bindTexture(textureIndex, TextureRole::Normal);
            } else if (type == "texture_emissive" && material.emissiveTexture < 0) {
                material.emissiveTexture = bindTexture(textureIndex, TextureRole::Emissive);
            } else if (type == "texture_ao" && material.aoTexture < 0) {
                material.aoTexture = bindTexture(textureIndex, TextureRole::Scalar);
            } else if (type == "texture_metallic" && metallicModelIndex < 0) {
                metallicModelIndex = textureIndex;
            } else if (type == "texture_roughness" && roughnessModelIndex < 0) {
                roughnessModelIndex = textureIndex;
            }
        }
        // One file reported as both metalness and roughness is a packed glTF-style map (G/B channels), not two
        // single-channel maps; sampling its R channel would be wrong, so it is ignored.
        if (metallicModelIndex >= 0 && metallicModelIndex != roughnessModelIndex) {
            material.metallicTexture = bindTexture(static_cast<uint32_t>(metallicModelIndex), TextureRole::Scalar);
        }
        if (roughnessModelIndex >= 0 && metallicModelIndex != roughnessModelIndex) {
            material.roughnessTexture = bindTexture(static_cast<uint32_t>(roughnessModelIndex), TextureRole::Scalar);
        }
    }
    for (size_t i = 0; i < import.materials.size(); i++) {
        MaterialImport& material = import.materials[i];
        GPUGLTFMaterial& constants = material.constants;
        constants = {};
        constants.colorFactors = glm::vec4(1.f);
        // Metalness defaults to a dielectric and roughness to 0.8 unless a map provides them; a map drives its channel at full scale.
        const bool hasOrm = material.metalRoughTexture >= 0;
        const float metallicFactor = hasOrm || material.metallicTexture >= 0 ? 1.f : 0.f;
        const float roughnessFactor = hasOrm || material.roughnessTexture >= 0 ? 1.f : 0.8f;
        constants.metal_rough_factors = glm::vec4(metallicFactor, roughnessFactor, 0.f, 0.f);
        constants.normalTexID = -1;
        constants.emissiveTexID = constants.metallicTexID = constants.roughnessTexID = constants.aoTexID = -1;
        constants.flags = material.colorTexture >= 0 ? MATERIAL_FLAG_PBR_TEXTURES : 0;

        glm::vec3 emissive(0.f);
        if (i < model.materialInfo.size()) emissive = model.materialInfo[i].emissive;
        // An emissive map with no emissive color (FBX often leaves it black) still has to show.
        if (material.emissiveTexture >= 0 && glm::max(emissive.x, glm::max(emissive.y, emissive.z)) <= 0.f) emissive = glm::vec3(1.f);
        constants.emissiveFactors = glm::vec4(emissive, 0.f);
        const float opacity = i < model.materialInfo.size() ? model.materialInfo[i].opacity : 1.f;
        constants.colorFactors.w = opacity;
        if (opacity < 0.999f) constants.flags |= MATERIAL_FLAG_ALPHA_BLEND;
    }

    for (const MeshInstance& instance : model.instances) {
        if (instance.meshIndex >= import.meshes.size()) continue;
        import.instances.push_back({ instance.meshIndex, instance.worldTransform });
    }

    import.lights = std::move(model.lights);
    import.unitsPerMeter = model.unitsPerMeter;
    std::vector<SceneLight> emissiveLights = generateEmissiveLights(model, import);
    import.lights.insert(import.lights.end(), std::make_move_iterator(emissiveLights.begin()),
        std::make_move_iterator(emissiveLights.end()));

    return import;
}
