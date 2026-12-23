#include "scene.h"
#include "vk_engine.h"

void LoadedScene::clearAll()
{
    if (owner) {
        for (auto& [name, image] : images) {
            owner->forgetGlobalTexture(image.imageView);
        }
    }
}
