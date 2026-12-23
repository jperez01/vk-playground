#include "SDL_events.h"
#include <vk_types.h>

class Camera {
public:
    glm::vec3 position;
    float movementSpeed { 40.f }; // World units per second; adjusted in the Camera menu.
    // vertical rotation
    float pitch { 0.f };
    // horizontal rotation
    float yaw { 0.f };

    glm::mat4 getViewMatrix() const;
    glm::mat4 getRotationMatrix() const;

    void processSDLEvent(SDL_Event& e);
    // Forgets held movement keys, for when their release events will not arrive.
    void releaseKeys();

    void update(float deltaSeconds);

private:
    bool forwardHeld { false }, backHeld { false }, leftHeld { false }, rightHeld { false };
};
