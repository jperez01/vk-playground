#include <doctest.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <vk_loader.h>

#include "test_support.h"

namespace {

std::string base64(const std::vector<unsigned char>& bytes) {
    constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const size_t count = std::min<size_t>(3, bytes.size() - i);
        uint32_t group = 0;
        for (size_t j = 0; j < 3; j++) group = (group << 8) | (j < count ? bytes[i + j] : 0u);
        for (size_t j = 0; j < 4; j++) out += j <= count ? digits[(group >> (18 - 6 * j)) & 63] : '=';
    }
    return out;
}

// A glTF file with two triangles to build meshes from. Accessors: 0 = triangle at the origin, 1 = the same triangle
// moved by +5 on X, 2 = indices. Each triangle has an area of 0.5. `parts` holds the other top-level JSON members.
std::string gltf(const std::string& parts) {
    const float positions[] = {0, 0, 0, 1, 0, 0, 0, 1, 0, 5, 0, 0, 6, 0, 0, 5, 1, 0};
    const uint16_t indices[] = {0, 1, 2};
    std::vector<unsigned char> buffer(sizeof(positions) + sizeof(indices));
    std::memcpy(buffer.data(), positions, sizeof(positions));
    std::memcpy(buffer.data() + sizeof(positions), indices, sizeof(indices));

    return R"({"asset":{"version":"2.0"},"scene":0,
        "buffers":[{"byteLength":78,"uri":"data:application/octet-stream;base64,)" +
           base64(buffer) + R"("}],
        "bufferViews":[{"buffer":0,"byteOffset":0,"byteLength":72},{"buffer":0,"byteOffset":72,"byteLength":6}],
        "accessors":[
            {"bufferView":0,"byteOffset":0,"componentType":5126,"count":3,"type":"VEC3","min":[0,0,0],"max":[1,1,0]},
            {"bufferView":0,"byteOffset":36,"componentType":5126,"count":3,"type":"VEC3","min":[5,0,0],"max":[6,1,0]},
            {"bufferView":1,"componentType":5123,"count":3,"type":"SCALAR"}],)" +
           parts + "}";
}

SceneImport import(const std::string& parts) {
    const TempDir dir;
    auto result = importModel(dir.write("test.gltf", gltf(parts)));
    REQUIRE(result);
    return std::move(*result);
}

int32_t nodeIndex(const SceneImport& scene, std::string_view name) {
    const auto found = std::ranges::find(scene.nodes, name, &NodeImport::name);
    REQUIRE(found != scene.nodes.end());
    return static_cast<int32_t>(found - scene.nodes.begin());
}

const MaterialImport& material(const SceneImport& scene, std::string_view name) {
    const auto found = std::ranges::find(scene.materials, name, &MaterialImport::name);
    REQUIRE(found != scene.materials.end());
    return *found;
}

glm::vec3 translation(const glm::mat4& matrix) { return glm::vec3(matrix[3]); }

std::string triangleMesh() { return R"("meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":2}]}])"; }

// One mesh with a triangle per listed material.
std::string materialScene(const std::string& materials, int count) {
    std::string primitives;
    for (int i = 0; i < count; i++) {
        primitives += std::string(i ? "," : "") + R"({"attributes":{"POSITION":0},"indices":2,"material":)" +
                      std::to_string(i) + "}";
    }
    return R"("scenes":[{"nodes":[0]}],"nodes":[{"name":"root","mesh":0}],"meshes":[{"primitives":[)" + primitives +
           R"(]}],"materials":[)" + materials + "]";
}

}  // namespace

TEST_CASE("import: a missing or unreadable file gives nothing") {
    const TempDir dir;
    CHECK_FALSE(importModel(dir.file("missing.gltf")));
    CHECK_FALSE(importModel(dir.write("broken.gltf", "not json")));
}

TEST_CASE("import: nodes keep their parents, transforms and meshes") {
    const SceneImport scene = import(R"("scenes":[{"nodes":[0]}],"nodes":[
        {"name":"parent","translation":[10,0,0],"children":[1]},
        {"name":"child","translation":[0,5,0],"mesh":0}],)" +
                                     triangleMesh());
    const int32_t parent = nodeIndex(scene, "parent");
    const int32_t child = nodeIndex(scene, "child");
    CHECK(scene.nodes[child].parent == parent);
    CHECK(near(translation(scene.nodes[child].local), {0.f, 5.f, 0.f}));
    CHECK(near(translation(scene.nodes[child].world), {10.f, 5.f, 0.f}));
    CHECK(scene.nodes[parent].mesh == -1);
    CHECK(scene.nodes[child].mesh == 0);
    for (size_t i = 0; i < scene.nodes.size(); i++) CHECK(scene.nodes[i].parent < static_cast<int32_t>(i));
}

TEST_CASE("import: each mesh's indices point at its own vertices in the shared buffer") {
    const SceneImport scene = import(R"("scenes":[{"nodes":[0,1]}],
        "nodes":[{"name":"a","mesh":0},{"name":"b","mesh":1}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":2}]},
                  {"primitives":[{"attributes":{"POSITION":1},"indices":2}]}])");
    REQUIRE(scene.meshes.size() == 2);

    const auto checkMesh = [&](std::string_view node, float firstX) {
        const SurfaceImport& surface = scene.meshes[scene.nodes[nodeIndex(scene, node)].mesh].surfaces.at(0);
        REQUIRE(surface.count == 3);
        for (uint32_t i = 0; i < surface.count; i++) {
            const float x = scene.vertices.at(scene.indices.at(surface.startIndex + i)).position.x;
            CHECK(x >= firstX);
            CHECK(x <= firstX + 1.f);
        }
        CHECK(near(surface.bounds.origin, {firstX + 0.5f, 0.5f, 0.f}));
        CHECK(near(surface.bounds.extents, {0.5f, 0.5f, 0.f}));
    };
    checkMesh("a", 0.f);
    checkMesh("b", 5.f);
}

TEST_CASE("import: line meshes are skipped without shifting the triangle meshes") {
    const SceneImport scene = import(R"("scenes":[{"nodes":[0,1]}],
        "nodes":[{"name":"line","mesh":0},{"name":"triangle","mesh":1}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0},"mode":3}]},
                  {"primitives":[{"attributes":{"POSITION":1},"indices":2}]}])");
    CHECK(scene.meshes.size() == 1);
    CHECK(scene.nodes[nodeIndex(scene, "line")].mesh == -1);
    CHECK(scene.nodes[nodeIndex(scene, "triangle")].mesh == 0);
    CHECK(near(scene.meshes.at(0).surfaces.at(0).bounds.origin, {5.5f, 0.5f, 0.f}));
}

TEST_CASE("import: a file with only lines loads with no meshes") {
    const TempDir dir;
    const auto scene = importModel(dir.write("lines.obj", "v 0 0 0\nv 1 0 0\nv 1 1 0\nl 1 2\nl 2 3\n"));
    REQUIRE(scene);
    CHECK(scene->meshes.empty());
    CHECK(scene->indices.empty());
}

TEST_CASE("import: a light stays attached to its node") {
    const SceneImport scene = import(R"("extensionsUsed":["KHR_lights_punctual"],
        "extensions":{"KHR_lights_punctual":{"lights":[
            {"name":"lamp","type":"point","color":[1,0.5,0],"intensity":4}]}},
        "scenes":[{"nodes":[0]}],"nodes":[{"name":"room","mesh":0,"children":[1]},
            {"name":"lamp","translation":[0,3,0],"extensions":{"KHR_lights_punctual":{"light":0}}}],)" +
                                     triangleMesh());
    REQUIRE(scene.lights.size() == 1);
    const SceneLight& light = scene.lights[0];
    CHECK(light.type == LightType::Point);
    CHECK(light.node == nodeIndex(scene, "lamp"));
    CHECK(near(light.position, glm::vec3(0.f)));
    CHECK(near(light.color, {1.f, 0.5f, 0.f}));
    CHECK(light.intensity == doctest::Approx(4.f));
}

TEST_CASE("import: glTF material factors and alpha modes") {
    const SceneImport scene = import(materialScene(R"(
        {"name":"opaque","pbrMetallicRoughness":
            {"baseColorFactor":[0.2,0.4,0.6,1],"metallicFactor":0.25,"roughnessFactor":0.75}},
        {"name":"mask","alphaMode":"MASK","alphaCutoff":0.3,"doubleSided":true},
        {"name":"blend","alphaMode":"BLEND"})",
                                                   3));
    const GPUGLTFMaterial& opaque = material(scene, "opaque").constants;
    CHECK(near(glm::vec3(opaque.colorFactors), {0.2f, 0.4f, 0.6f}));
    CHECK(opaque.metal_rough_factors.x == doctest::Approx(0.25f));
    CHECK(opaque.metal_rough_factors.y == doctest::Approx(0.75f));
    CHECK(opaque.emissiveFactors.w == 0.f);
    CHECK((opaque.flags & (MATERIAL_FLAG_ALPHA_BLEND | MATERIAL_FLAG_TWO_SIDED)) == 0);

    const GPUGLTFMaterial& mask = material(scene, "mask").constants;
    CHECK(mask.emissiveFactors.w == doctest::Approx(0.3f));
    CHECK((mask.flags & MATERIAL_FLAG_TWO_SIDED) != 0);
    CHECK((mask.flags & MATERIAL_FLAG_ALPHA_BLEND) == 0);

    CHECK((material(scene, "blend").constants.flags & MATERIAL_FLAG_ALPHA_BLEND) != 0);
}

TEST_CASE("import: textures load once, with the right color space and one sampler per use") {
    const SceneImport scene = import(R"("images":[{"uri":"color.png"},{"uri":"metal_rough.png"}],
        "samplers":[{"magFilter":9728,"minFilter":9728,"wrapS":33071,"wrapT":33648},{}],
        "textures":[{"source":0,"sampler":0},{"source":0,"sampler":1},{"source":1}],)" +
                                     materialScene(R"(
        {"name":"clamped","pbrMetallicRoughness":
            {"baseColorTexture":{"index":0},"metallicRoughnessTexture":{"index":2}}},
        {"name":"default","pbrMetallicRoughness":{"baseColorTexture":{"index":1}}})",
                                                   2));
    const MaterialImport& clamped = material(scene, "clamped");
    const MaterialImport& standard = material(scene, "default");

    CHECK(scene.textures.size() == 2);
    REQUIRE(clamped.colorTexture.index >= 0);
    CHECK(clamped.colorTexture.index == standard.colorTexture.index);
    CHECK(scene.textures[clamped.colorTexture.index].srgb);

    REQUIRE(clamped.metalRoughTexture.index >= 0);
    CHECK_FALSE(scene.textures[clamped.metalRoughTexture.index].srgb);
    CHECK(clamped.metallicTexture.index == -1);
    CHECK(clamped.roughnessTexture.index == -1);

    const SamplerDesc& sampler = clamped.colorTexture.sampler;
    CHECK(sampler.addressU == VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    CHECK(sampler.addressV == VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT);
    CHECK(sampler.magFilter == VK_FILTER_NEAREST);
    CHECK(sampler.minFilter == VK_FILTER_NEAREST);
    CHECK_FALSE(sampler.mipmapped);
    CHECK(standard.colorTexture.sampler == SamplerDesc{});
}

TEST_CASE("import: each texture and sampler pair counts once, whichever material input uses it") {
    SamplerDesc clamped;
    clamped.addressU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

    SceneImport scene;
    CHECK(sampledTextures(scene).empty());

    MaterialImport first;
    first.colorTexture.index = 0;
    first.metalRoughTexture.index = 1;
    first.normalTexture.index = 2;
    first.emissiveTexture.index = 3;
    first.metallicTexture.index = 4;
    first.roughnessTexture.index = 5;
    first.aoTexture.index = 6;
    MaterialImport second;
    second.colorTexture.index = 0;  // same texture and sampler as `first`
    second.normalTexture = {2, clamped};
    scene.materials = {first, second};

    const auto textures = sampledTextures(scene);
    CHECK(textures.size() == 8);
    for (int i = 0; i < 7; i++) CHECK(textures.contains({i, SamplerDesc{}}));
    CHECK(textures.contains({2, clamped}));
}

TEST_CASE("import: an emissive surface becomes a light at its center") {
    const SceneImport scene = import(R"("scenes":[{"nodes":[0]}],
        "nodes":[{"name":"sign","translation":[10,0,0],"mesh":0}],
        "meshes":[{"primitives":[{"attributes":{"POSITION":0},"indices":2,"material":0}]}],
        "materials":[{"emissiveFactor":[0,1,0]}])");
    REQUIRE(scene.lights.size() == 1);
    const SceneLight& light = scene.lights[0];
    CHECK(light.emissive);
    CHECK(light.node == nodeIndex(scene, "sign"));
    CHECK(near(light.position, {1.f / 3.f, 1.f / 3.f, 0.f}));
    CHECK(near(light.color, {0.f, 1.f, 0.f}));
    CHECK(light.intensity == doctest::Approx(0.5f));  // emission 1 times area 0.5
}
