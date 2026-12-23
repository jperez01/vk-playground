#include <doctest.h>

#include <camera.h>
#include <glm/gtc/constants.hpp>

#include "test_support.h"

namespace {

void key(Camera& camera, SDL_Keycode code, bool down) {
    SDL_Event event{};
    event.type = down ? SDL_KEYDOWN : SDL_KEYUP;
    event.key.keysym.sym = code;
    camera.processSDLEvent(event);
}

void moveMouse(Camera& camera, int x, int y) {
    SDL_Event event{};
    event.type = SDL_MOUSEMOTION;
    event.motion.xrel = x;
    event.motion.yrel = y;
    camera.processSDLEvent(event);
}

Camera cameraAtOrigin() {
    Camera camera;
    camera.position = glm::vec3(0.f);
    camera.movementSpeed = 10.f;
    return camera;
}

}  // namespace

TEST_CASE("camera: W moves forward by speed times time") {
    Camera camera = cameraAtOrigin();
    key(camera, SDLK_w, true);
    camera.update(0.5f);
    CHECK(near(camera.position, {0.f, 0.f, -5.f}));
}

TEST_CASE("camera: movement follows the direction it faces") {
    Camera camera = cameraAtOrigin();
    camera.yaw = glm::half_pi<float>();  // turned right
    key(camera, SDLK_w, true);
    camera.update(1.f);
    CHECK(near(camera.position, {10.f, 0.f, 0.f}));
}

TEST_CASE("camera: diagonal movement is not faster") {
    Camera camera = cameraAtOrigin();
    key(camera, SDLK_w, true);
    key(camera, SDLK_d, true);
    camera.update(1.f);
    CHECK(glm::length(camera.position) == doctest::Approx(10.f));
}

TEST_CASE("camera: opposite keys cancel, and releasing one resumes the other") {
    Camera camera = cameraAtOrigin();
    key(camera, SDLK_w, true);
    key(camera, SDLK_s, true);
    camera.update(1.f);
    CHECK(near(camera.position, glm::vec3(0.f)));

    key(camera, SDLK_s, false);
    camera.update(1.f);
    CHECK(near(camera.position, {0.f, 0.f, -10.f}));
}

TEST_CASE("camera: releaseKeys stops movement") {
    Camera camera = cameraAtOrigin();
    key(camera, SDLK_w, true);
    key(camera, SDLK_a, true);
    camera.releaseKeys();
    camera.update(1.f);
    CHECK(near(camera.position, glm::vec3(0.f)));
}

TEST_CASE("camera: pitch stops at straight up and straight down") {
    Camera camera = cameraAtOrigin();
    moveMouse(camera, 0, -100000);
    CHECK(camera.pitch == doctest::Approx(glm::half_pi<float>()));
    moveMouse(camera, 0, 100000);
    CHECK(camera.pitch == doctest::Approx(-glm::half_pi<float>()));
}

TEST_CASE("camera: the view matrix puts what is ahead on the negative Z axis") {
    Camera camera = cameraAtOrigin();
    camera.position = {1.f, 2.f, 3.f};
    camera.yaw = glm::half_pi<float>();
    const glm::vec3 ahead(camera.getViewMatrix() * glm::vec4(6.f, 2.f, 3.f, 1.f));
    CHECK(near(ahead, {0.f, 0.f, -5.f}));
}
