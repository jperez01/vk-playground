#include <doctest.h>

#include <memory>

#include <app/scene_picking.h>
#include <glm/gtc/matrix_transform.hpp>
#include <scene.h>

#include "test_support.h"

using Editor::intersectBox;
using Editor::LocalBox;
using Editor::Ray;

namespace {

constexpr glm::vec2 kRectPosition(100.f, 50.f);
constexpr glm::vec2 kRectSize(800.f, 400.f);
constexpr LocalBox kUnitBox{glm::vec3(0.f), glm::vec3(1.f)};

// Same projection as VulkanEngine::run: near and far swapped, Y flipped.
glm::mat4 engineProjection() {
    glm::mat4 projection = glm::perspective(glm::radians(70.f), kRectSize.x / kRectSize.y, 1000.f, 0.1f);
    projection[1][1] *= -1.f;
    return projection;
}

std::shared_ptr<MeshNode> meshNode(glm::vec3 center, glm::vec3 halfExtents) {
    auto node = std::make_shared<MeshNode>();
    node->mesh = std::make_shared<MeshAsset>();
    GeoSurface surface{};
    surface.bounds = {center, halfExtents};
    node->mesh->surfaces.push_back(surface);
    return node;
}

}  // namespace

TEST_CASE("picking: the middle of the viewport looks straight ahead") {
    const glm::vec3 eye(1.f, 2.f, 3.f);
    const glm::mat4 view = glm::lookAt(eye, glm::vec3(4.f, 2.f, 3.f), glm::vec3(0.f, 1.f, 0.f));
    const Ray ray =
        Editor::viewportRay(kRectPosition + kRectSize * 0.5f, kRectPosition, kRectSize, view, engineProjection());
    CHECK(near(ray.origin, eye));
    CHECK(near(ray.direction, {1.f, 0.f, 0.f}));
}

TEST_CASE("picking: the top-left corner looks up and to the left") {
    const Ray ray = Editor::viewportRay(kRectPosition, kRectPosition, kRectSize, glm::mat4(1.f), engineProjection());
    CHECK(ray.direction.x < 0.f);
    CHECK(ray.direction.y > 0.f);
    CHECK(ray.direction.z < 0.f);
}

TEST_CASE("picking: a ray through a point's pixel passes through that point") {
    const glm::vec3 eye(3.f, 4.f, 8.f);
    const glm::vec3 target(-1.f, 0.5f, 2.f);
    const glm::mat4 view = glm::lookAt(eye, glm::vec3(0.f), glm::vec3(0.f, 1.f, 0.f));
    const glm::vec4 clip = engineProjection() * view * glm::vec4(target, 1.f);
    const glm::vec2 pixel = kRectPosition + (glm::vec2(clip) / clip.w * 0.5f + 0.5f) * kRectSize;

    const Ray ray = Editor::viewportRay(pixel, kRectPosition, kRectSize, view, engineProjection());
    CHECK(near(ray.direction, glm::normalize(target - eye)));
}

TEST_CASE("picking: a ray enters a box at its near face") {
    const auto distance = intersectBox({{0.f, 0.f, 5.f}, {0.f, 0.f, -1.f}}, glm::mat4(1.f), kUnitBox);
    REQUIRE(distance);
    CHECK(*distance == doctest::Approx(4.f));
}

TEST_CASE("picking: distance stays in world units when the box is moved, turned and scaled") {
    const glm::mat4 world = glm::translate(glm::mat4(1.f), glm::vec3(0.f, 0.f, -10.f)) *
                            glm::rotate(glm::mat4(1.f), glm::radians(90.f), glm::vec3(0.f, 1.f, 0.f)) *
                            glm::scale(glm::mat4(1.f), glm::vec3(3.f, 1.f, 1.f));
    const auto distance = intersectBox({glm::vec3(0.f), {0.f, 0.f, -1.f}}, world, kUnitBox);
    REQUIRE(distance);
    CHECK(*distance == doctest::Approx(7.f));
}

TEST_CASE("picking: rays that do not enter the box from outside give nothing") {
    const glm::mat4 identity(1.f);
    const glm::vec3 forward(0.f, 0.f, -1.f);
    CHECK_FALSE(intersectBox({{3.f, 0.f, 5.f}, forward}, identity, kUnitBox));   // passes beside it
    CHECK_FALSE(intersectBox({{0.f, 0.f, -5.f}, forward}, identity, kUnitBox));  // box is behind
    CHECK_FALSE(intersectBox({glm::vec3(0.f), forward}, identity, kUnitBox));    // starts inside
}

TEST_CASE("picking: a box flattened by a zero scale cannot be hit") {
    const glm::mat4 flat = glm::scale(glm::mat4(1.f), glm::vec3(1.f, 1.f, 0.f));
    CHECK_FALSE(intersectBox({{0.f, 0.f, 5.f}, {0.f, 0.f, -1.f}}, flat, kUnitBox));
}

TEST_CASE("picking: a node's box covers its children, in the node's own space") {
    const auto parent = meshNode(glm::vec3(0.f), glm::vec3(1.f));
    const auto child = meshNode(glm::vec3(0.f), glm::vec3(1.f));
    child->localTransform = glm::translate(glm::mat4(1.f), glm::vec3(4.f, 0.f, 0.f));
    parent->children.push_back(child);
    parent->localTransform = glm::translate(glm::mat4(1.f), glm::vec3(100.f));  // must not matter
    parent->refreshTransform(glm::mat4(1.f));

    const auto box = Editor::nodeLocalBox(*parent);
    REQUIRE(box);
    CHECK(near(box->center, {2.f, 0.f, 0.f}));
    CHECK(near(box->halfExtents, {3.f, 1.f, 1.f}));
}

TEST_CASE("picking: a node without geometry has no box") {
    Node parent;
    parent.children.push_back(std::make_shared<Node>());
    CHECK_FALSE(Editor::nodeLocalBox(parent));
}
