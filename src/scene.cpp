#include "scene.h"
#include "vk_engine.h"

#include <vk_deletion_queue.h>

void LoadedScene::clearAll()
{
    if (owner) {
        for (auto& [name, image] : images) {
            owner->forgetGlobalTexture(image.imageView);
        }
        for (VkSampler sampler : samplers) {
            owner->forgetGlobalSampler(sampler);
        }
    }
    for (auto& sampler : samplers) {
        vkutil::deferDestroySampler(sampler);
    }
}
