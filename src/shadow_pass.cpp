#include "shadow_pass.h"

#include <algorithm>
#include <limits>

#include <rendering_math.h>
#include <vk_images.h>
#include <vk_initializers.h>
#include <vk_pipelines.h>
#include <vk_resources.h>

namespace {
// The first cascade starts at shadow distance / this, so cascade resolution is not spent on the first centimeters.
constexpr float firstCascadeDivisor = 400.f;
}  // namespace

void ShadowPass::init(VkDevice device, VmaAllocator allocator, VkDescriptorSetLayout sceneLayout) {
    static_assert(SHADOW_CASCADE_COUNT == learning::kShadowCascadeCount);
    for (AllocatedImage& map : maps_) {
        map = vkutil::createImage(device, allocator, VkExtent3D{SHADOW_MAP_SIZE, SHADOW_MAP_SIZE, 1},
                                  VK_FORMAT_D32_SFLOAT,
                                  VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false);
    }

    VkShaderModule vertexShader;
    VkShaderModule fragmentShader;
    if (!vkutil::loadShaderModule("shadow.vert", device, &vertexShader) ||
        !vkutil::loadShaderModule("shadow.frag", device, &fragmentShader)) {
        fmt::println("Error when building the shadow shader modules");
        abort();
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUShadowPushConstants);
    VkPipelineLayoutCreateInfo layoutInfo = vkinit::pipelineLayoutCreateInfo();
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &sceneLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &pipelineLayout_));

    PipelineBuilder builder;
    builder.setShaders(vertexShader, fragmentShader);
    builder.setInputTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    builder.setPolygonMode(VK_POLYGON_MODE_FILL);
    builder.setMultisamplingNone();
    builder.disableBlending();
    builder.setDepthOnly();
    builder.setDepthFormat(maps_[0].imageFormat);
    builder.pipelineLayout = pipelineLayout_;
    pipeline_ = builder.buildPipeline(device);
    if (pipeline_ == VK_NULL_HANDLE) abort();

    vkDestroyShaderModule(device, fragmentShader, nullptr);
    vkDestroyShaderModule(device, vertexShader, nullptr);
}

void ShadowPass::destroy(VkDevice device) {
    for (AllocatedImage& map : maps_) map = {};
    vkDestroyPipeline(device, pipeline_, nullptr);
    vkDestroyPipelineLayout(device, pipelineLayout_, nullptr);
    pipeline_ = VK_NULL_HANDLE;
    pipelineLayout_ = VK_NULL_HANDLE;
}

void ShadowPass::update(const ShadowSettings& settings, const std::optional<ShadowCaster>& caster,
                        const ShadowCamera& camera, const GpuScene& scene, GPUSceneData& sceneData) {
    active_ = settings.enabled && caster && !scene.empty() && glm::dot(caster->direction, caster->direction) > 1e-8f &&
              settings.distance > 1.f && camera.aspect > 0.f;
    sceneData.shadowLightIndex = caster ? caster->lightIndex : -1;
    sceneData.shadowEnabled = active_ ? 1 : 0;
    if (!active_) return;

    // Bounding sphere of everything that can cast a shadow.
    glm::vec3 lowest(std::numeric_limits<float>::max());
    glm::vec3 highest(std::numeric_limits<float>::lowest());
    for (const GpuSceneObject& object : scene.objects()) {
        lowest = glm::min(lowest, object.worldBounds.center - object.worldBounds.halfExtents);
        highest = glm::max(highest, object.worldBounds.center + object.worldBounds.halfExtents);
    }

    learning::ShadowCascadeInput input{};
    input.view = camera.view;
    input.fovY = camera.fovY;
    input.aspect = camera.aspect;
    input.nearPlane = std::max(camera.nearPlane, settings.distance / firstCascadeDivisor);
    input.shadowDistance = settings.distance;
    input.lightDirection = caster->direction;
    input.sceneCenter = (lowest + highest) * 0.5f;
    input.sceneRadius = glm::length(highest - lowest) * 0.5f;
    input.mapSize = SHADOW_MAP_SIZE;
    const learning::ShadowCascadeSet cascades = learning::computeShadowCascades(input);

    glm::vec4 splits(0.f), texelSizes(0.f), depthBiases(0.f);
    for (int i = 0; i < SHADOW_CASCADE_COUNT; i++) {
        viewProj_[i] = cascades.viewProj[i];
        sceneData.cascadeViewProj[i] = cascades.viewProj[i];
        splits[i] = cascades.splitFar[i];
        texelSizes[i] = cascades.texelWorldSize[i];
        // Bias is authored in texels along the light; the shader compares in [0,1] depth.
        depthBiases[i] = settings.depthBiasTexels * cascades.texelWorldSize[i] / cascades.depthRange[i];
    }
    sceneData.cascadeSplits = splits;
    sceneData.cascadeTexelSize = texelSizes;
    sceneData.cascadeDepthBias = depthBiases;
    sceneData.shadowNormalBiasTexels = settings.normalBiasTexels;
}

void ShadowPass::record(VkCommandBuffer cmd, VkDescriptorSet globalDescriptor, const GpuScene& scene,
                        CpuDrawList& drawList) {
    const VkExtent2D extent{SHADOW_MAP_SIZE, SHADOW_MAP_SIZE};
    const auto& objects = scene.objects();

    for (int cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++) {
        AllocatedImage& map = maps_[cascade];
        vkutil::transitionImage(
            cmd, map.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);

        VkRenderingAttachmentInfo depthAttachment =
            vkinit::depthAttachmentInfo(map.imageView, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        VkRenderingInfo renderInfo{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO};
        renderInfo.renderArea = VkRect2D{{0, 0}, extent};
        renderInfo.layerCount = 1;
        renderInfo.pDepthAttachment = &depthAttachment;
        vkCmdBeginRendering(cmd, &renderInfo);

        if (active_) {
            const VkViewport viewport{
                0.f, 0.f, static_cast<float>(SHADOW_MAP_SIZE), static_cast<float>(SHADOW_MAP_SIZE), 0.f, 1.f};
            const VkRect2D scissor{{0, 0}, extent};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            // No culling: open, single-sided geometry must still block light.
            vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
            vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
            vkCmdSetDepthTestEnable(cmd, VK_TRUE);
            vkCmdSetDepthWriteEnable(cmd, VK_TRUE);
            vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelineLayout_, 0, 1, &globalDescriptor, 0,
                                    nullptr);
            vkCmdPushConstants(cmd, pipelineLayout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(GPUShadowPushConstants),
                               &viewProj_[cascade]);

            // Opaque casters inside the cascade's box, culled on the CPU in every cull mode.
            const auto casterIds =
                drawList.prepareOpaqueCasters(scene, learning::extractFrustumPlanes(viewProj_[cascade]));
            VkBuffer lastIndexBuffer = VK_NULL_HANDLE;
            for (uint32_t objectId : casterIds) {
                const GpuSceneObject& object = objects[objectId];
                if (object.indexBuffer != lastIndexBuffer) {
                    lastIndexBuffer = object.indexBuffer;
                    vkCmdBindIndexBuffer(cmd, object.indexBuffer, 0, VK_INDEX_TYPE_UINT32);
                }
                vkCmdDrawIndexed(cmd, object.indexCount, 1, object.firstIndex, 0, objectId);
            }
        }

        vkCmdEndRendering(cmd);
        vkutil::transitionImage(
            cmd, map.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
}
