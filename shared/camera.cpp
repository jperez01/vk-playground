#include "camera.h"
#include "glm/gtx/quaternion.hpp"
#include "glm/gtx/transform.hpp"

glm::mat4 Camera::getViewMatrix() const
{
    // to create a correct model view, we need to move the world in opposite
    // direction to the camera
    //  so we will create the camera model matrix and invert
    glm::mat4 cameraTranslation = glm::translate(glm::mat4(1.f), position);
    glm::mat4 cameraRotation = getRotationMatrix();
    return glm::inverse(cameraTranslation * cameraRotation);
}

glm::mat4 Camera::getRotationMatrix() const
{
    // fairly typical FPS style camera. we join the pitch and yaw rotations into
    // the final rotation matrix

    glm::quat pitchRotation = glm::angleAxis(pitch, glm::vec3 { 1.f, 0.f, 0.f });
    glm::quat yawRotation = glm::angleAxis(yaw, glm::vec3 { 0.f, -1.f, 0.f });

    return glm::toMat4(yawRotation) * glm::toMat4(pitchRotation);
}

void Camera::processSDLEvent(SDL_Event& e)
{
    if (e.type == SDL_KEYDOWN || e.type == SDL_KEYUP) {
        const bool held = e.type == SDL_KEYDOWN;
        if (e.key.keysym.sym == SDLK_w) { forwardHeld = held; }
        if (e.key.keysym.sym == SDLK_s) { backHeld = held; }
        if (e.key.keysym.sym == SDLK_a) { leftHeld = held; }
        if (e.key.keysym.sym == SDLK_d) { rightHeld = held; }
    }

    if (e.type == SDL_MOUSEMOTION) {
        yaw += (float)e.motion.xrel / 200.f;
        // Stop at straight up and down so the view never turns upside down.
        pitch = glm::clamp(pitch - (float)e.motion.yrel / 200.f, -glm::half_pi<float>(), glm::half_pi<float>());
    }
}

void Camera::releaseKeys()
{
    forwardHeld = backHeld = leftHeld = rightHeld = false;
}

void Camera::update(float deltaSeconds)
{
    const glm::vec3 velocity(float(rightHeld) - float(leftHeld), 0.f, float(backHeld) - float(forwardHeld));
    const float lengthSquared = glm::dot(velocity, velocity);
    if (lengthSquared == 0.f) return;
    const glm::vec3 direction = lengthSquared > 1.f ? velocity / glm::sqrt(lengthSquared) : velocity;
    const glm::mat4 cameraRotation = getRotationMatrix();
    position += glm::vec3(cameraRotation * glm::vec4(direction * movementSpeed * deltaSeconds, 0.f));
}
