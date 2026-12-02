// Cascaded shadow maps for one directional light: fits the cascades to the camera, renders their depth, and
// publishes the result in the scene uniforms for basic.slang.

#pragma once

#include <vk_types.h>

#include <array>
#include <optional>

#include "cpu_draw_list.h"
#include "gpu_scene.h"

struct ShadowSettings {
    bool enabled { true };            // cascaded sun shadows
    float distance { 4000.f };        // world units from the camera that the cascades cover
    float normalBiasTexels { 1.5f };  // receiver offset along the normal
    float depthBiasTexels { 1.5f };   // constant depth bias along the light direction
};

// The light the cascades are rendered for.
struct ShadowCaster {
    glm::vec3 direction; // direction the light travels
    int lightIndex;      // index in the uploaded light list; -1 is the editor sun
};

// The camera the cascades are fitted to.
struct ShadowCamera {
    glm::mat4 view;
    float fovY;      // radians
    float aspect;    // width / height
    float nearPlane;
};

class ShadowPass {
public:
    // Creates the cascade maps and the depth-only pipeline. `sceneLayout` is the global (mesh) descriptor set layout.
    void init(VkDevice device, VmaAllocator allocator, VkDescriptorSetLayout sceneLayout);
    // The GPU must be idle.
    void destroy(VkDevice device);

    const AllocatedImage& map(int cascade) const { return maps_[cascade]; }

    // Fits the cascades and writes them, and whether shadows render this frame, into `sceneData`. No caster (or an
    // empty scene) turns shadows off.
    void update(const ShadowSettings& settings, const std::optional<ShadowCaster>& caster, const ShadowCamera& camera,
        const GpuScene& scene, GPUSceneData& sceneData);

    // Renders the cascades from the opaque objects. The maps are always transitioned (cleared and empty when shadows
    // are off) so their descriptors never see an undefined layout. Outside any rendering scope.
    void record(VkCommandBuffer cmd, VkDescriptorSet globalDescriptor, const GpuScene& scene, CpuDrawList& drawList);

private:
    std::array<AllocatedImage, SHADOW_CASCADE_COUNT> maps_;
    std::array<glm::mat4, SHADOW_CASCADE_COUNT> viewProj_ {};
    VkPipeline pipeline_ { VK_NULL_HANDLE };
    VkPipelineLayout pipelineLayout_ { VK_NULL_HANDLE };
    bool active_ { false }; // this frame renders shadows
};
