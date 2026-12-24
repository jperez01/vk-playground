#include <vk_loader.h>

#include <algorithm>
#include <iostream>
#include <unordered_map>

#include "model/model.h"

namespace {

constexpr size_t kMaxEmissiveLights = 192;      // leaves room for authored lights under MAX_SCENE_LIGHTS
constexpr float kEmissiveClusterMeters = 1.5f;  // emissive surfaces closer than this merge into one light
constexpr float kEmissiveLightRangeMeters = 8.f;

// Turns emissive surfaces into point lights so they light their surroundings, not just themselves. Each surface's
// emission is its material's emissive color times the average emissive texel (read from the smallest DDS mip), times
// its world-space area; nearby surfaces are merged and only the strongest clusters are kept.
std::vector<SceneLight> generateEmissiveLights(const Model& model, const SceneImport& import) {
    std::unordered_map<std::string, glm::vec3> textureAverages;
    std::vector<glm::vec3> materialRadiance(import.materials.size(), glm::vec3(0.f));
    for (size_t m = 0; m < import.materials.size(); m++) {
        const MaterialImport& material = import.materials[m];
        const glm::vec3 factor(material.constants.emissiveFactors);
        if (glm::max(factor.x, glm::max(factor.y, factor.z)) <= 0.f) continue;

        glm::vec3 average(1.f);  // textures that cannot be read on the CPU count as white
        if (material.emissiveTexture.index >= 0) {
            const std::string& path = import.textures[material.emissiveTexture.index].filePath;
            auto cached = textureAverages.find(path);
            if (cached == textureAverages.end()) {
                const auto color = path.empty() ? std::nullopt : ddsAverageLinearColor(path);
                cached = textureAverages
                             .emplace(path, color ? glm::vec3((*color)[0], (*color)[1], (*color)[2]) : glm::vec3(1.f))
                             .first;
            }
            average = cached->second;
        }
        materialRadiance[m] = factor * average;
    }

    struct Cluster {
        glm::vec3 weightedPosition{0.f};
        glm::vec3 power{0.f};  // emitted intensity per color channel, in file (meter) units
        float weight{0.f};
        int32_t node{-1};  // nearest common ancestor of the nodes that feed it
    };
    std::unordered_map<uint64_t, Cluster> clusters;
    const float unitsPerMeter = model.unitsPerMeter;
    const float cellSize = kEmissiveClusterMeters * unitsPerMeter;
    const float areaToSquareMeters = 1.f / (unitsPerMeter * unitsPerMeter);
    size_t emissiveSurfaces = 0;

    // Parents have lower indices than their children, so the higher of two indices is the one to move up.
    auto commonAncestor = [&](int32_t a, int32_t b) {
        while (a != b) {
            if (a > b)
                a = import.nodes[a].parent;
            else
                b = import.nodes[b].parent;
        }
        return a;
    };

    for (size_t n = 0; n < import.nodes.size(); n++) {
        const NodeImport& node = import.nodes[n];
        if (node.mesh < 0) continue;
        for (const SurfaceImport& surface : import.meshes[node.mesh].surfaces) {
            const glm::vec3 radiance = materialRadiance[surface.material];
            if (glm::max(radiance.x, glm::max(radiance.y, radiance.z)) <= 0.f) continue;

            double area = 0.0;
            glm::dvec3 centroid(0.0);
            for (uint32_t i = 0; i + 2 < surface.count; i += 3) {
                const glm::vec3 p0(node.world *
                                   glm::vec4(import.vertices[import.indices[surface.startIndex + i]].position, 1.f));
                const glm::vec3 p1(
                    node.world * glm::vec4(import.vertices[import.indices[surface.startIndex + i + 1]].position, 1.f));
                const glm::vec3 p2(
                    node.world * glm::vec4(import.vertices[import.indices[surface.startIndex + i + 2]].position, 1.f));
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
            const uint64_t key = (uint64_t(cell.x) & 0x1FFFFF) | ((uint64_t(cell.y) & 0x1FFFFF) << 21) |
                                 ((uint64_t(cell.z) & 0x1FFFFF) << 42);
            Cluster& cluster = clusters[key];
            cluster.node =
                cluster.weight > 0.f ? commonAncestor(cluster.node, static_cast<int32_t>(n)) : static_cast<int32_t>(n);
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
        // Stored relative to the node; a node that cannot be inverted leaves the light in world space.
        const glm::mat4& world = import.nodes[cluster.node].world;
        if (std::abs(glm::determinant(glm::dmat4(world))) > 0.0) {
            light.node = cluster.node;
            light.position = glm::vec3(glm::inverse(world) * glm::vec4(light.position, 1.f));
        }
        light.intensity = glm::max(cluster.power.x, glm::max(cluster.power.y, cluster.power.z));
        light.color = cluster.power / light.intensity;
        light.range = kEmissiveLightRangeMeters;
        light.emissive = true;
        lights.push_back(std::move(light));
    }
    if (!lights.empty()) {
        std::cerr << "Generated " << lights.size() << " emissive lights from " << emissiveSurfaces
                  << " emissive surfaces (" << clusters.size() << " clusters)\n";
    }
    return lights;
}

}  // namespace

std::set<std::pair<int, SamplerDesc>> sampledTextures(const SceneImport& import) {
    std::set<std::pair<int, SamplerDesc>> used;
    for (const MaterialImport& material : import.materials) {
        for (const MaterialTexture* texture :
             {&material.colorTexture, &material.metalRoughTexture, &material.normalTexture, &material.emissiveTexture,
              &material.metallicTexture, &material.roughnessTexture, &material.aoTexture}) {
            if (texture->index >= 0) used.emplace(texture->index, texture->sampler);
        }
    }
    return used;
}

std::optional<SceneImport> importModel(const std::string& filePath) {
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

        SurfaceImport surface{};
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
        } else {
            surface.bounds = Bounds{glm::vec3(0.f), glm::vec3(0.f)};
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
            const SamplerDesc& sampler = info.textureSamplers[t];
            auto bind = [&](TextureRole role) { return MaterialTexture{bindTexture(textureIndex, role), sampler}; };
            if (type == "texture_diffuse" && material.colorTexture.index < 0) {
                material.colorTexture = bind(TextureRole::Color);
            } else if (type == "texture_specular" && material.metalRoughTexture.index < 0) {
                material.metalRoughTexture = bind(TextureRole::MetalRough);
            } else if (type == "texture_normal" && material.normalTexture.index < 0) {
                material.normalTexture = bind(TextureRole::Normal);
            } else if (type == "texture_emissive" && material.emissiveTexture.index < 0) {
                material.emissiveTexture = bind(TextureRole::Emissive);
            } else if (type == "texture_ao" && material.aoTexture.index < 0) {
                material.aoTexture = bind(TextureRole::Scalar);
            } else if (type == "texture_metallic" && metallicModelIndex < 0) {
                metallicModelIndex = textureIndex;
            } else if (type == "texture_roughness" && roughnessModelIndex < 0) {
                roughnessModelIndex = textureIndex;
            }
        }
        // One file reported as both metalness and roughness is a packed glTF-style map (G/B channels), not two
        // single-channel maps; sampling its R channel would be wrong, so it is ignored.
        if (metallicModelIndex >= 0 && metallicModelIndex != roughnessModelIndex) {
            material.metallicTexture.index =
                bindTexture(static_cast<uint32_t>(metallicModelIndex), TextureRole::Scalar);
        }
        if (roughnessModelIndex >= 0 && metallicModelIndex != roughnessModelIndex) {
            material.roughnessTexture.index =
                bindTexture(static_cast<uint32_t>(roughnessModelIndex), TextureRole::Scalar);
        }
    }
    for (size_t i = 0; i < import.materials.size(); i++) {
        MaterialImport& material = import.materials[i];
        GPUGLTFMaterial& constants = material.constants;
        constants = {};
        constants.colorFactors = glm::vec4(1.f);
        // Metalness defaults to a dielectric and roughness to 0.8 unless a map provides them; a map drives its channel
        // at full scale.
        const bool hasOrm = material.metalRoughTexture.index >= 0;
        const float metallicFactor = hasOrm || material.metallicTexture.index >= 0 ? 1.f : 0.f;
        const float roughnessFactor = hasOrm || material.roughnessTexture.index >= 0 ? 1.f : 0.8f;
        constants.metal_rough_factors = glm::vec4(metallicFactor, roughnessFactor, 1.f, 1.f);
        constants.normalTexID = -1;
        constants.emissiveTexID = constants.metallicTexID = constants.roughnessTexID = constants.aoTexID = -1;
        constants.flags = material.colorTexture.index >= 0 ? MATERIAL_FLAG_PBR_TEXTURES : 0;

        glm::vec3 emissive(0.f);
        bool gltf = false;
        // Other formats have no alpha mode: a textured material cuts out mostly transparent texels.
        float alphaCutoff = material.colorTexture.index >= 0 ? 0.5f : 0.f;
        if (i < model.materialInfo.size()) {
            const MaterialInfo& info = model.materialInfo[i];
            material.name = info.name;
            emissive = info.emissive;
            gltf = info.gltf;
            constants.metal_rough_factors.z = info.normalScale;
            constants.metal_rough_factors.w = std::clamp(info.occlusionStrength, 0.f, 1.f);
            if (gltf) {
                alphaCutoff = info.alphaMode == AlphaMode::Mask ? info.alphaCutoff : 0.f;
                if (info.alphaMode == AlphaMode::Blend) constants.flags |= MATERIAL_FLAG_ALPHA_BLEND;
                if (info.twoSided) constants.flags |= MATERIAL_FLAG_TWO_SIDED;
            }
            if (info.metalRough) {
                constants.colorFactors = info.metalRough->baseColor;
                constants.metal_rough_factors.x = info.metalRough->metallic;
                constants.metal_rough_factors.y = info.metalRough->roughness;
                constants.flags |= MATERIAL_FLAG_PBR_TEXTURES;
            }
        }
        if (gltf) constants.flags |= MATERIAL_FLAG_GLTF_MAPS;
        // An emissive map with no emissive color (FBX often leaves it black) still has to show. In glTF black means
        // off.
        if (!gltf && material.emissiveTexture.index >= 0 &&
            glm::max(emissive.x, glm::max(emissive.y, emissive.z)) <= 0.f)
            emissive = glm::vec3(1.f);
        constants.emissiveFactors = glm::vec4(emissive, alphaCutoff);
    }

    import.nodes = std::move(model.nodes);

    import.lights = std::move(model.lights);
    import.unitsPerMeter = model.unitsPerMeter;
    std::vector<SceneLight> emissiveLights = generateEmissiveLights(model, import);
    import.lights.insert(import.lights.end(), std::make_move_iterator(emissiveLights.begin()),
                         std::make_move_iterator(emissiveLights.end()));

    return import;
}
