#include "scene.h"
#include "vk_engine.h"

void LoadedScene::clearAll() {
    if (owner) {
        for (int slot : textureSlots) {
            owner->releaseGlobalTexture(slot);
        }
    }
}
