#include "vk_engine.h"

#include "vk_images.h"
#include "vk_descriptors.h"
#include "upload_batch.h"
#include "surface_binder.h"
#include "runtime_paths.h"
#include "rendering_math.h"
#include "runtime_shader_files.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>

#include <SDL.h>
#include <SDL_vulkan.h>

#include <vk_initializers.h>
#include <vk_types.h>

#include "VkBootstrap.h"

#include "imgui_impl_sdl2.h"
#include "imgui_impl_vulkan.h"

#include <glm/gtx/transform.hpp>

#define VMA_IMPLEMENTATION
#include <iostream>

#include "vk_mem_alloc.h"
#include "app/ui.h"
#include <vk_resources.h>

namespace {
constexpr const char* editorFontFile = "fonts/NotoSans-Regular.ttf";
constexpr float editorFontSize = 18.0f;

// The camera projection is reverse-Z: it is built with near and far swapped (see VulkanEngine::run).
constexpr float cameraFovYDegrees = 70.f;
constexpr float cameraNearPlane = 0.1f;
constexpr float cameraFarPlane = 10000.f;
}  // namespace

static VKAPI_ATTR VkBool32 VKAPI_CALL onDebugMessage(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                     VkDebugUtilsMessageTypeFlagsEXT type,
                                                     const VkDebugUtilsMessengerCallbackDataEXT* data,
                                                     void* validationErrors) {
    if (severity == VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT &&
        (type & VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT)) {
        ++*static_cast<std::atomic<uint32_t>*>(validationErrors);
    }
    std::printf("[%s: %s]\n%s\n", vkb::to_string_message_severity(severity), vkb::to_string_message_type(type),
                data->pMessage);
    return VK_FALSE;
}

void VulkanEngine::init(const EngineOptions& options) {
    const auto fontPath = vkutil::runtimePath(editorFontFile);
    if (!std::filesystem::is_regular_file(fontPath)) {
        throw std::runtime_error("Missing editor font: " + fontPath.string());
    }
    for (const char* shaderFile : runtimeShaderFiles) {
        const auto shaderPath = vkutil::runtimePath(shaderFile);
        if (!std::filesystem::is_regular_file(shaderPath)) {
            throw std::runtime_error("Missing shader: " + shaderPath.string());
        }
    }

    // We initialize SDL and create a window with it.
    // Opt in to per-monitor DPI awareness so Windows doesn't bitmap-stretch (blur) the window on scaled displays.
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_Init(SDL_INIT_VIDEO);

    SDL_WindowFlags window_flags =
        (SDL_WindowFlags)(SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                          (options.showWindow ? SDL_WINDOW_SHOWN : SDL_WINDOW_HIDDEN));

    // Open at ~80% of the primary display's usable area (excludes taskbar) instead of a fixed 720p.
    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(0, &usableBounds) == 0 && usableBounds.w > 0 && usableBounds.h > 0) {
        windowExtent.width = std::max<uint32_t>(1280, static_cast<uint32_t>(usableBounds.w * 0.8f));
        windowExtent.height = std::max<uint32_t>(720, static_cast<uint32_t>(usableBounds.h * 0.8f));
    }

    window = SDL_CreateWindow("Vulkan Engine", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, windowExtent.width,
                              windowExtent.height, window_flags);
    SDL_SetWindowMinimumSize(window, 640, 480);

    initVulkan(options.validation);

    initSwapchain();

    initCommands();

    initSyncStructures();

    initDescriptors();

    initDefaultData();

    initPipelines();

    assetStreamer.init(this);

    initImGui();
}

void VulkanEngine::initDefaultData() {
    UploadBatch batch(uploadContext);

    // 3 default textures, white, grey, black. 1 pixel each
    uint32_t white = glm::packUnorm4x8(glm::vec4(1, 1, 1, 1));
    whiteImage =
        batch.uploadImage((void*)&white, VkExtent3D{1, 1, 1}, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);

    uint32_t grey = glm::packUnorm4x8(glm::vec4(0.66f, 0.66f, 0.66f, 1));
    greyImage =
        batch.uploadImage((void*)&grey, VkExtent3D{1, 1, 1}, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);

    uint32_t flatNormal = glm::packUnorm4x8(glm::vec4(0.5f, 0.5f, 1.f, 1.f));
    flatNormalImage = batch.uploadImage((void*)&flatNormal, VkExtent3D{1, 1, 1}, VK_FORMAT_R8G8B8A8_UNORM,
                                        VK_IMAGE_USAGE_SAMPLED_BIT);

    // occlusion 1, roughness 1, metal 0
    uint32_t neutralOrm = glm::packUnorm4x8(glm::vec4(1.f, 1.f, 0.f, 1.f));
    neutralOrmImage = batch.uploadImage((void*)&neutralOrm, VkExtent3D{1, 1, 1}, VK_FORMAT_R8G8B8A8_UNORM,
                                        VK_IMAGE_USAGE_SAMPLED_BIT);

    uint32_t black = glm::packUnorm4x8(glm::vec4(0, 0, 0, 0));
    blackImage =
        batch.uploadImage((void*)&black, VkExtent3D{1, 1, 1}, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);

    // checkerboard image
    uint32_t magenta = glm::packUnorm4x8(glm::vec4(1, 0, 1, 1));
    std::array<uint32_t, 16 * 16> pixels;  // for 16x16 checkerboard texture
    for (int x = 0; x < 16; x++) {
        for (int y = 0; y < 16; y++) {
            pixels[y * 16 + x] = ((x % 2) ^ (y % 2)) ? magenta : black;
        }
    }

    errorCheckerboardImage =
        batch.uploadImage(pixels.data(), VkExtent3D{16, 16, 1}, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT);
    batch.submitAndWait();

    VkSamplerCreateInfo sampl = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};

    sampl.magFilter = VK_FILTER_NEAREST;
    sampl.minFilter = VK_FILTER_NEAREST;
    sampl.minLod = 0.f;
    sampl.maxLod = VK_LOD_CLAMP_NONE;

    VK_CHECK(vkCreateSampler(device, &sampl, nullptr, &defaultSamplerNearest));

    sampl.magFilter = VK_FILTER_LINEAR;
    sampl.minFilter = VK_FILTER_LINEAR;
    sampl.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    vkutil::applyAnisotropy(sampl, maxSamplerAnisotropy);
    VK_CHECK(vkCreateSampler(device, &sampl, nullptr, &defaultSamplerLinear));
}

void VulkanEngine::cleanup() {
    // make sure the gpu has stopped doing its things
    assetStreamer.shutdown();
    vkDeviceWaitIdle(device);

    meshPipelines.clearResources(device);
    editorGuides.cleanup(device);

    // Explicitly clear global resources so their RAII destructors fire before the device is destroyed
    drawImage = {};
    depthImage = {};
    shadowPass.destroy(device);
    bloomPass.destroy(device);
    depthPyramidPass.destroy(device);
    clusterCullPass.destroy(device);
    postProcessingImage = {};
    whiteImage = {};
    blackImage = {};
    greyImage = {};
    flatNormalImage = {};
    neutralOrmImage = {};
    errorCheckerboardImage = {};
    loadedScenes.clear();
    gpuScene.release();
    gpuCuller.destroy(device);

    for (auto& frame : frames) {
        frame.sceneDataBuffer = {};
        frame.lightBuffer = {};
        frame.clusterBuffer = {};
    }
    deletionQueue.flushAll(device, allocator);

    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    for (int i = 0; i < FRAME_OVERLAP; i++) {
        vkDestroyCommandPool(device, frames[i].commandPool, nullptr);
        vkDestroySemaphore(device, frames[i].swapchainSemaphore, nullptr);
    }
    vkDestroySemaphore(device, timelineSemaphore, nullptr);

    vkDestroyCommandPool(device, uploadContext.commandPool, nullptr);
    gpuProfiler.destroy(device);
    vkDestroyFence(device, uploadContext.fence, nullptr);

    if (defaultSamplerLinear != VK_NULL_HANDLE) {
        vkDestroySampler(device, defaultSamplerLinear, nullptr);
    }
    if (defaultSamplerNearest != VK_NULL_HANDLE) {
        vkDestroySampler(device, defaultSamplerNearest, nullptr);
    }
    for (const auto& [desc, sampler] : materialSamplers) {
        vkDestroySampler(device, sampler, nullptr);
    }
    materialSamplers.clear();

    vkDestroyPipeline(device, postProcessPipeline, nullptr);
    vkDestroyPipelineLayout(device, postProcessPipelineLayout, nullptr);

    vkDestroyDescriptorPool(device, globalDescriptorAllocator.pool, nullptr);
    vkDestroyDescriptorPool(device, imguiPool, nullptr);

    vkDestroyDescriptorSetLayout(device, gpuSceneDataDescriptorLayout, nullptr);
    vkDestroyDescriptorSetLayout(device, postProcessImageLayout, nullptr);

    destroySwapchain();

    vkDestroySurfaceKHR(instance, surface, nullptr);

    vkutil::setDeletionQueue(nullptr);
    vmaDestroyAllocator(allocator);

    vkDestroyDevice(device, nullptr);
    vkb::destroy_debug_utils_messenger(instance, debug_messenger);
    vkDestroyInstance(instance, nullptr);

    SDL_DestroyWindow(window);
}

bool VulkanEngine::beginFrame(uint32_t& swapchainImageIndex) {
    // Wait for the submit that last used this frame slot (FRAME_OVERLAP frames ago),
    // so the CPU can record this frame while the GPU works on the previous one.
    uint64_t waitValue = getCurrentFrame().frameTimelineValue;
    if (waitValue > 0) {
        VkSemaphoreWaitInfo waitInfo{};
        waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        waitInfo.pNext = nullptr;
        waitInfo.flags = 0;
        waitInfo.semaphoreCount = 1;
        waitInfo.pSemaphores = &timelineSemaphore;
        waitInfo.pValues = &waitValue;

        VK_CHECK(vkWaitSemaphores(device, &waitInfo, UINT64_MAX));
    }

    const uint32_t slot = getCurrentFrameSlot();
    gpuProfiler.collect(device, slot);

    const uint64_t completedValue = completedTimelineValue();
    deletionQueue.collect(device, allocator, completedValue);
    applyPendingTextureWrites(slot);
    assetStreamer.retire(completedValue);

    VkResult e = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, getCurrentFrame().swapchainSemaphore, nullptr,
                                       &swapchainImageIndex);
    if (e == VK_ERROR_OUT_OF_DATE_KHR) {
        resizeRequested = true;
        return false;
    }
    if (e == VK_SUBOPTIMAL_KHR) {
        resizeRequested = true;
    } else {
        VK_CHECK(e);
    }

    // Reuse a presentation fence only after its previous request has retired.
    if (swapchainPresentPending[swapchainImageIndex]) {
        VK_CHECK(vkWaitForFences(device, 1, &swapchainPresentFences[swapchainImageIndex], VK_TRUE, UINT64_MAX));
        VK_CHECK(vkResetFences(device, 1, &swapchainPresentFences[swapchainImageIndex]));
        swapchainPresentPending[swapchainImageIndex] = false;
    }

    return true;
}

VkCommandBuffer VulkanEngine::beginCommandBuffer() {
    // the slot's previous submit has finished (waited in beginFrame), so the command buffer can be reset and
    // re-recorded
    VkCommandBuffer cmd = getCurrentFrame().mainCommandBuffer;
    VK_CHECK(vkResetCommandBuffer(cmd, 0));

    // this command buffer is submitted exactly once per recording
    VkCommandBufferBeginInfo cmdBeginInfo = vkinit::commandBufferBeginInfo(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);

    VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));
    gpuProfiler.reset(cmd, getCurrentFrameSlot());
    return cmd;
}

// Renders the scene geometry into the draw image with depth.
void VulkanEngine::recordGeometryPass(VkCommandBuffer cmd) {
    // The culling modes are different workloads: restart the window when the mode changes.
    if (cullMode != geometryRecordMode) {
        geometryRecordMode = cullMode;
        geometryRecordWindow.reset();
        // Pending GPU counters belong to the Gpu mode; drop them so they never publish after a mode switch.
        gpuCuller.discardPending();
        gpuProfiler.discardCullSamples();
    }
    const uint32_t slot = getCurrentFrameSlot();

    gpuProfiler.begin(cmd, slot, GpuPass::Geometry);
    depthPyramidPass.prepare(cmd, slot);

    std::chrono::steady_clock::duration prepareElapsed{};
    if (cullMode == CullMode::Gpu) {
        prepareElapsed = recordGpuCulling(cmd);
    }
    vkutil::transitionImage(cmd, depthImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    // Discard the old color while ordering the previous frame's bloom and tonemap reads before reuse.
    vkutil::transitionImage(cmd, drawImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkClearValue clearValue{};
    clearValue.color = {{0.020f, 0.022f, 0.025f, 1.0f}};
    VkRenderingAttachmentInfo colorAttachment =
        vkinit::attachmentInfo(drawImage.imageView, &clearValue, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingAttachmentInfo depthAttachment =
        vkinit::depthAttachmentInfo(depthImage.imageView, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);

    VkRenderingInfo renderInfo = vkinit::renderingInfo(drawExtent, &colorAttachment, &depthAttachment);

    vkCmdBeginRendering(cmd, &renderInfo);
    auto start = std::chrono::steady_clock::now();
    if (cullMode == CullMode::Gpu) {
        drawGeometryGpuCulled(cmd);
    } else {
        drawGeometry(cmd);
    }

    geometryRecordElapsed = (std::chrono::steady_clock::now() - start) + prepareElapsed;

    vkCmdEndRendering(cmd);
    gpuProfiler.end(cmd, slot, GpuPass::Geometry);
}

void VulkanEngine::recordLateGeometryPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    gpuProfiler.begin(cmd, slot, GpuPass::LateGeometry);

    if (cullMode == CullMode::Gpu) {
        const auto start = std::chrono::steady_clock::now();
        if (!gpuScene.empty()) {
            gpuCuller.recordLate(cmd, slot);
        }
        // The late draws load and extend the early pass's color and depth.
        vkutil::memoryBarrier(
            cmd,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

        VkRenderingAttachmentInfo colorAttachment =
            vkinit::attachmentInfo(drawImage.imageView, nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        VkRenderingAttachmentInfo depthAttachment =
            vkinit::depthAttachmentInfo(depthImage.imageView, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        depthAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        VkRenderingInfo renderInfo = vkinit::renderingInfo(drawExtent, &colorAttachment, &depthAttachment);

        vkCmdBeginRendering(cmd, &renderInfo);
        drawLateGeometryGpuCulled(cmd);
        vkCmdEndRendering(cmd);
        geometryRecordElapsed += std::chrono::steady_clock::now() - start;
    }

    const std::chrono::duration<float, std::milli> totalMs = geometryRecordElapsed;
    geometryRecordWindow.push(totalMs.count());
    stats.geometryRecordTime = totalMs.count();
    stats.geometryRecordTimeAvg = geometryRecordWindow.mean();
    stats.geometryRecordTimeMax = geometryRecordWindow.max();
    stats.geometryRecordSamples = geometryRecordWindow.sampleCount();

    // The bloom and tonemap passes read the finished draw image from compute.
    vkutil::transitionImage(cmd, drawImage.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
    gpuProfiler.end(cmd, slot, GpuPass::LateGeometry);
}

// Builds the depth pyramid from the early geometry depth, when the late cull will read it (see DepthPyramidPass).
void VulkanEngine::recordDepthPyramidPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    // The profiler needs both queries every frame, even when nothing is recorded between them.
    gpuProfiler.begin(cmd, slot, GpuPass::DepthPyramid);
    if (cullMode == CullMode::Gpu && occlusionCulling && !gpuScene.empty()) {
        depthPyramidPass.record(cmd, slot, depthImage, drawExtent);
    }
    gpuProfiler.end(cmd, slot, GpuPass::DepthPyramid);
}

PostSettings VulkanEngine::activePostSettings() const {
    if (usesPostProcessing(sceneData.viewMode)) return post;
    return {.exposure = 1.f, .tonemapOperator = TONEMAP_NONE, .bloom = {.enabled = false}};
}

// Builds the bloom chain from the HDR draw image (see BloomPass).
void VulkanEngine::recordBloomPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    gpuProfiler.begin(cmd, slot, GpuPass::Bloom);
    bloomPass.record(cmd, drawImage, drawExtent, activePostSettings().bloom);
    gpuProfiler.end(cmd, slot, GpuPass::Bloom);
}

// Tonemaps the draw image, with bloom added, into the post processing image with a compute dispatch.
void VulkanEngine::recordTonemapPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();

    gpuProfiler.begin(cmd, slot, GpuPass::Tonemap);
    vkutil::transitionImage(cmd, postProcessingImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipeline);
    const glm::vec2 bloomUvPerTexel = bloomPass.uvPerTexel(drawExtent);
    const PostSettings settings = activePostSettings();
    GPUTonemapPushConstants tonemapConstants{};
    tonemapConstants.exposure = settings.exposure;
    tonemapConstants.tonemapOperator = settings.tonemapOperator;
    tonemapConstants.bloomIntensity = settings.bloom.active() ? settings.bloom.intensity : 0.f;
    tonemapConstants.bloomUvPerTexelX = bloomUvPerTexel.x;
    tonemapConstants.bloomUvPerTexelY = bloomUvPerTexel.y;
    vkCmdPushConstants(cmd, postProcessPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tonemapConstants),
                       &tonemapConstants);

    const VkDescriptorImageInfo drawInfo{
        .sampler = VK_NULL_HANDLE, .imageView = drawImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo postInfo{
        .sampler = VK_NULL_HANDLE, .imageView = postProcessingImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkDescriptorImageInfo bloomInfo{
        .sampler = bloomPass.sampler(), .imageView = bloomPass.outputView(), .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet writes[3] = {
        vkinit::imageDescriptorWrite(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &drawInfo),
        vkinit::imageDescriptorWrite(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &postInfo),
        vkinit::imageDescriptorWrite(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &bloomInfo),
    };
    vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipelineLayout, 0, 3, writes);

    vkCmdDispatch(cmd, (uint32_t)std::ceil(drawExtent.width / 16.0), (uint32_t)std::ceil(drawExtent.height / 16.0), 1);

    gpuProfiler.end(cmd, slot, GpuPass::Tonemap);
}

// Copies the post processing image into the swapchain image.
void VulkanEngine::recordBlitPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex) {
    const uint32_t slot = getCurrentFrameSlot();

    // transition the post processing image and the swapchain image into their correct transfer layouts
    gpuProfiler.begin(cmd, slot, GpuPass::Blit);
    vkutil::transitionImage(cmd, postProcessingImage.image, VK_IMAGE_LAYOUT_GENERAL,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                            VK_ACCESS_2_TRANSFER_READ_BIT);

    VkImageLayout swapchainOldLayout =
        swapchainImageInitialized[swapchainImageIndex] ? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR : VK_IMAGE_LAYOUT_UNDEFINED;
    vkutil::transitionImage(cmd, swapchainImages[swapchainImageIndex], swapchainOldLayout,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, 0,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    // execute a copy from the post processing image into the swapchain
    vkutil::copyImageToImage(cmd, postProcessingImage.image, swapchainImages[swapchainImageIndex], drawExtent,
                             swapchainExtent);

    gpuProfiler.end(cmd, slot, GpuPass::Blit);
}

// Draws the ImGui overlay on top of the swapchain image.
void VulkanEngine::recordUiPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex) {
    const uint32_t slot = getCurrentFrameSlot();

    // set swapchain image layout to Attachment Optimal so we can draw it
    gpuProfiler.begin(cmd, slot, GpuPass::Ui);
    vkutil::transitionImage(cmd, swapchainImages[swapchainImageIndex], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo colorAttachment = vkinit::attachmentInfo(
        swapchainImageViews[swapchainImageIndex], nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    VkRenderingInfo renderInfo = vkinit::renderingInfo(swapchainExtent, &colorAttachment, nullptr);

    vkCmdBeginRendering(cmd, &renderInfo);

    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

    vkCmdEndRendering(cmd);
    gpuProfiler.end(cmd, slot, GpuPass::Ui);
}

// Finishes the command buffer, submits it and presents the swapchain image.
void VulkanEngine::submitAndPresent(VkCommandBuffer cmd, uint32_t swapchainImageIndex) {
    // set swapchain image layout to Present so we can show it
    vkutil::transitionImage(cmd, swapchainImages[swapchainImageIndex], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_NONE, VK_ACCESS_2_NONE);
    swapchainImageInitialized[swapchainImageIndex] = true;

    // finalize the command buffer (we can no longer add commands, but it can now be executed)
    VK_CHECK(vkEndCommandBuffer(cmd));

    // the submit waits on the swapchain acquire semaphore and signals the per-image render semaphore plus the frame
    // timeline

    VkCommandBufferSubmitInfo cmdinfo = vkinit::commandBufferSubmitInfo(cmd);

    timelineValue++;
    getCurrentFrame().frameTimelineValue = timelineValue;

    VkSemaphoreSubmitInfo waitInfo =
        vkinit::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, getCurrentFrame().swapchainSemaphore);

    VkSemaphoreSubmitInfo signalInfos[2];
    signalInfos[0] = vkinit::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                                                 swapchainRenderSemaphores[swapchainImageIndex]);
    signalInfos[1] = vkinit::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timelineSemaphore);
    signalInfos[1].value = timelineValue;

    VkSubmitInfo2 submit = vkinit::submitInfo(&cmdinfo, 2, signalInfos, 1, &waitInfo);

    VK_CHECK(vkQueueSubmit2(graphicsQueue, 1, &submit, VK_NULL_HANDLE));
    deletionQueue.setPendingValue(timelineValue + 1);

    // present the image we just rendered to, waiting on its render semaphore
    // so drawing commands have finished before the image is displayed to the user
    VkPresentInfoKHR presentInfo = vkinit::presentInfo();

    presentInfo.pSwapchains = &swapchain;
    presentInfo.swapchainCount = 1;

    presentInfo.pWaitSemaphores = &swapchainRenderSemaphores[swapchainImageIndex];
    presentInfo.waitSemaphoreCount = 1;

    presentInfo.pImageIndices = &swapchainImageIndex;

    VkSwapchainPresentFenceInfoEXT presentFenceInfo{};
    presentFenceInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT;
    presentFenceInfo.swapchainCount = 1;
    presentFenceInfo.pFences = &swapchainPresentFences[swapchainImageIndex];
    presentInfo.pNext = &presentFenceInfo;

    VkResult presentResult = vkQueuePresentKHR(graphicsQueue, &presentInfo);
    if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR) {
        resizeRequested = true;
    } else {
        VK_CHECK(presentResult);
    }
    // OUT_OF_DATE still enqueues the present wait and its retirement fence.
    swapchainPresentPending[swapchainImageIndex] = true;
    // Every submitted frame advances the slot, including an out-of-date present.
    frameNumber++;
}

void VulkanEngine::draw() {
    uint32_t swapchainImageIndex;
    if (!beginFrame(swapchainImageIndex)) {
        return;
    }
    VkCommandBuffer cmd = beginCommandBuffer();
    assetStreamer.recordUploads(cmd);
    // The table is rebuilt before this frame records against it, so a scene replaced this frame is never drawn stale.
    if (gpuSceneVersion != sceneStructureVersion) {
        rebuildGpuScene(cmd);
    }
    syncGpuSceneSlot(getCurrentFrameSlot());

    uploadSceneData(cmd);
    recordShadowPass(cmd);
    recordClusterCullPass(cmd);
    recordGeometryPass(cmd);
    recordDepthPyramidPass(cmd);
    recordLateGeometryPass(cmd);
    recordBloomPass(cmd);
    recordTonemapPass(cmd);
    recordBlitPass(cmd, swapchainImageIndex);
    recordUiPass(cmd, swapchainImageIndex);

    submitAndPresent(cmd, swapchainImageIndex);
}

// Rebuilds the GPU scene table and records its upload into `cmd`. Frames in flight keep the old buffers, so nothing
// waits; each slot rebinds on its own turn (syncGpuSceneSlot). Runs only when the scene structure changes.
void VulkanEngine::rebuildGpuScene(VkCommandBuffer cmd) {
    gpuScene.rebuild(loadedScenes, cmd);
    gpuProfiler.discardCullSamples();
    gpuSceneVersion = sceneStructureVersion;
}

void VulkanEngine::syncGpuSceneSlot(uint32_t slot) {
    if (slotSceneVersion[slot] == gpuSceneVersion) return;
    gpuCuller.resizeSlot(slot, gpuScene);
    vkutil::writeBuffer(device, frames[slot].globalDescriptor, GLOBAL_BINDING_OBJECTS,
                        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, gpuScene.objectBuffer());
    slotSceneVersion[slot] = gpuSceneVersion;
}

void VulkanEngine::markTransformsDirty(const Node& node) {
    // A stale table is rebuilt (and fully uploaded) before the next frame records.
    if (gpuSceneVersion != sceneStructureVersion) return;
    gpuScene.markTransformsDirty(node);
}

// Replaces the scene registered under key. The next updateScene rebuilds the GPU table.
void VulkanEngine::setScene(const std::string& key, std::shared_ptr<LoadedScene> scene) {
    loadedScenes[key] = std::move(scene);
    sceneStructureVersion++;
}

// The culling dispatch must be recorded outside the rendering instance begun afterwards. Returns the CPU time spent:
// CPU geometry recording time is the visibility work plus the draw loop in every mode, so the modes compare fairly.
// The GPU path does its transparent sort in prepare() before the render pass begins.
std::chrono::steady_clock::duration VulkanEngine::recordGpuCulling(VkCommandBuffer cmd) {
    const auto prepareStart = std::chrono::steady_clock::now();
    const uint32_t slot = getCurrentFrameSlot();

    // Publishes the counters of this slot's previous GPU-culled frame, so these stats describe that earlier frame.
    if (const auto previous = gpuCuller.collect(slot)) {
        stats.candidateSurfaces = previous->candidates;
        stats.culledSurfaces = previous->candidates - previous->visibleSurfaces;
        stats.drawcallCount = static_cast<int>(previous->visibleSurfaces);
        stats.triangleCount = static_cast<int>(previous->visibleTriangles);
        stats.lateSurfaces = previous->lateSurfaces;
        stats.occludedSurfaces = previous->occludedSurfaces;
    }

    gpuCuller.prepare(slot, gpuScene, glm::vec3(glm::inverse(sceneData.view)[3]));
    if (!gpuScene.empty()) {
        DepthPyramidBinding pyramid = depthPyramidPass.binding(slot, drawExtent);
        if (pyramid.mipCount == 0) {
            // The descriptor must still name a valid image; the shader never reads it without mips.
            pyramid.view = whiteImage.imageView;
            pyramid.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        if (!occlusionCulling) pyramid.mipCount = 0;
        gpuCuller.recordEarly(cmd, slot, gpuScene, pyramid, gpuProfiler);
    } else {
        stats.lateSurfaces = 0;
        stats.occludedSurfaces = 0;
        stats.candidateSurfaces = 0;
        stats.culledSurfaces = 0;
        stats.drawcallCount = 0;
        stats.triangleCount = 0;
    }
    return std::chrono::steady_clock::now() - prepareStart;
}

namespace {

// Dynamic state: opaque pass - depth test+write on. Cull mode follows the material (SurfaceBinder).
void setOpaqueState(VkCommandBuffer cmd) {
    vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetDepthTestEnable(cmd, VK_TRUE);
    vkCmdSetDepthWriteEnable(cmd, VK_TRUE);
    vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);
}

// Dynamic state: transparent pass - depth test on but writes off
void setTransparentState(VkCommandBuffer cmd) {
    vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetDepthTestEnable(cmd, VK_TRUE);
    vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
    vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);
}

// Sets the dynamic viewport, scissor and opaque state, then records the opaque draws.
template <class DrawOpaque>
void recordOpaqueDraws(VkCommandBuffer cmd, SurfaceBinder& binder, VkExtent2D extent, DrawOpaque&& drawOpaque) {
    const VkViewport viewport{0.f, 0.f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.f, 1.f};
    const VkRect2D scissor{{0, 0}, extent};
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    setOpaqueState(cmd);
    drawOpaque(binder);
}

// Records the editor guides, then the transparent draws. Follows recordOpaqueDraws in the same rendering scope or a
// later one; the guide pipeline sets viewport and scissor itself, and replaces the mesh bindings.
template <class DrawTransparent>
void recordGuidesAndTransparent(VkCommandBuffer cmd, SurfaceBinder& binder, VkDescriptorSet globalDescriptor,
                                const EditorGuides& guides, const glm::mat4& viewProjection, VkExtent2D extent,
                                DrawTransparent&& drawTransparent) {
    // Guides use the opaque depth buffer, but do not occlude transparent models.
    guides.draw(cmd, globalDescriptor, viewProjection, extent);
    binder.invalidatePipeline();

    setTransparentState(cmd);
    drawTransparent(binder);
}

GPULight toGpuLight(const SceneLight& light, const glm::mat4& transform, float unitsPerMeter,
                    const LightingSettings& settings) {
    // Intensity is defined per meter^2; shader distances are world units.
    const bool directional = light.type == LightType::Directional;
    const float radiusScale = directional ? 1.f : unitsPerMeter * unitsPerMeter;
    const float importedScale = light.emissive ? settings.emissiveScale
                                : directional  ? settings.directionalScale
                                               : settings.punctualScale;
    GPULight out{};
    out.color = light.color * light.intensity * importedScale * radiusScale;
    out.position = glm::vec3(transform * glm::vec4(light.position, 1.f));
    const glm::vec3 direction = glm::mat3(transform) * light.direction;
    out.direction = glm::dot(direction, direction) > 0.f ? glm::normalize(direction) : glm::vec3(0.f, -1.f, 0.f);
    out.type = static_cast<uint32_t>(light.type);
    out.range = std::max(light.range, 0.01f) * unitsPerMeter;
    if (light.type == LightType::Spot) {
        const float cosOuter = std::cos(light.outerConeAngle);
        const float cosInner = std::cos(light.innerConeAngle);
        out.spotScale = 1.f / std::max(cosInner - cosOuter, 1e-4f);
        out.spotOffset = -cosOuter * out.spotScale;
    } else {
        out.spotScale = 0.f;
        out.spotOffset = 1.f;
    }
    return out;
}

}  // namespace

void VulkanEngine::gatherLights() {
    uploadedLights.lights.clear();
    uploadedLights.firstDirectional = -1;
    uint32_t enabled = 0;
    for (const auto& [key, scene] : loadedScenes) {
        for (const SceneLight& light : scene->lights) {
            if (!light.enabled || (light.emissive && !lighting.emissiveLights)) continue;
            enabled++;
            if (uploadedLights.lights.size() >= MAX_SCENE_LIGHTS) continue;
            if (light.type == LightType::Directional && uploadedLights.firstDirectional < 0) {
                uploadedLights.firstDirectional = static_cast<int>(uploadedLights.lights.size());
            }
            uploadedLights.lights.push_back(
                toGpuLight(light, scene->lightTransform(light), scene->unitsPerMeter, lighting));
        }
    }
    stats.enabledLights = enabled;
    sceneData.lightCount = static_cast<uint32_t>(uploadedLights.lights.size());
}

void VulkanEngine::uploadSceneData(VkCommandBuffer cmd) {
    FrameData& frame = getCurrentFrame();

    const size_t lightBytes = uploadedLights.lights.size() * sizeof(GPULight);
    if (lightBytes) {
        std::memcpy(frame.lightBuffer.info.pMappedData, uploadedLights.lights.data(), lightBytes);
        VK_CHECK(vmaFlushAllocation(allocator, frame.lightBuffer.allocation, 0, lightBytes));
    }

    GPUSceneData* sceneUniformData = (GPUSceneData*)frame.sceneDataBuffer.allocation->GetMappedData();
    *sceneUniformData = sceneData;
    // The sun sliders keep their values; only what the shader sees is zeroed.
    if (!lighting.sunEnabled) sceneUniformData->sunlightColor = glm::vec4(0.f);
    VK_CHECK(vmaFlushAllocation(allocator, frame.sceneDataBuffer.allocation, 0, sizeof(GPUSceneData)));

    // Transfers into the object buffer must be recorded outside any rendering scope.
    gpuScene.flushDirty(cmd, getCurrentFrameSlot());
}

void VulkanEngine::initShadowResources() {
    shadowPass.init(device, allocator, gpuSceneDataDescriptorLayout);
    for (int i = 0; i < SHADOW_CASCADE_COUNT; i++) {
        // Read with nearest sampling and compared manually in basic.slang.
        sceneData.shadowTexIDs[i] = addGlobalTexture(shadowPass.map(i).imageView, defaultSamplerNearest);
    }
}

// Picks the shadow caster and fits its cascades to the camera.
void VulkanEngine::updateShadowCascades() {
    // The caster is the editor sun when it is on, else the first enabled directional light.
    std::optional<ShadowCaster> caster;
    if (lighting.sunEnabled) {
        caster = ShadowCaster{glm::vec3(sceneData.sunlightDirection), -1};
    } else if (uploadedLights.firstDirectional >= 0) {
        const int index = uploadedLights.firstDirectional;
        caster = ShadowCaster{uploadedLights.lights[index].direction, index};
    }

    ShadowCamera camera{};
    camera.view = sceneData.view;
    camera.fovY = glm::radians(cameraFovYDegrees);
    camera.aspect =
        drawExtent.height > 0 ? static_cast<float>(drawExtent.width) / static_cast<float>(drawExtent.height) : 0.f;
    camera.nearPlane = cameraNearPlane;
    shadowPass.update(shadows, caster, camera, gpuScene, sceneData);
}

void VulkanEngine::recordShadowPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    gpuProfiler.begin(cmd, slot, GpuPass::Shadow);
    shadowPass.record(cmd, getCurrentFrame().globalDescriptor, gpuScene, cpuDrawList);
    gpuProfiler.end(cmd, slot, GpuPass::Shadow);
}

void VulkanEngine::recordClusterCullPass(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    gpuProfiler.begin(cmd, slot, GpuPass::ClusterCull);
    clusterCullPass.record(cmd, getCurrentFrame().globalDescriptor);
    gpuProfiler.end(cmd, slot, GpuPass::ClusterCull);
}

SurfaceBinder VulkanEngine::surfaceBinder(VkCommandBuffer cmd) {
    return {.cmd = cmd,
            .globalDescriptor = getCurrentFrame().globalDescriptor,
            .overridePipeline = sceneData.viewMode == VIEW_MODE_WIREFRAME ? meshPipelines.wireframe : VK_NULL_HANDLE};
}

// CPU path: one direct indexed draw per visible surface. firstInstance is the object id.
void VulkanEngine::drawGeometry(VkCommandBuffer cmd) {
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(sceneData.view)[3]);
    const auto& objects = gpuScene.objects();
    const auto opaqueIds =
        cullMode == CullMode::Cpu
            ? cpuDrawList.prepareFrustumCulled(gpuScene, cameraPos, learning::extractFrustumPlanes(sceneData.viewproj))
            : cpuDrawList.prepareUnculled(gpuScene, cameraPos);
    const auto transparentIds = cpuDrawList.transparentIds();
    stats.candidateSurfaces = static_cast<uint32_t>(objects.size());
    stats.culledSurfaces = stats.candidateSurfaces - static_cast<uint32_t>(opaqueIds.size() + transparentIds.size());

    stats.drawcallCount = 0;
    stats.triangleCount = 0;
    uint32_t drawCalls = 0;
    auto draw = [&](SurfaceBinder& binder, uint32_t objectId) {
        const GpuSceneObject& r = objects[objectId];
        binder.bind(r.pipeline, r.indexBuffer);
        stats.drawcallCount++;
        stats.triangleCount += r.indexCount / 3;
        vkCmdDrawIndexed(cmd, r.indexCount, 1, r.firstIndex, 0, objectId);
        drawCalls++;
    };

    const VkDescriptorSet globalDescriptor = getCurrentFrame().globalDescriptor;
    SurfaceBinder binder = surfaceBinder(cmd);
    recordOpaqueDraws(cmd, binder, drawExtent, [&](SurfaceBinder& binder) {
        for (uint32_t objectId : opaqueIds) draw(binder, objectId);
    });
    recordGuidesAndTransparent(cmd, binder, globalDescriptor, editorGuides, sceneData.viewproj, drawExtent,
                               [&](SurfaceBinder& binder) {
                                   for (uint32_t objectId : transparentIds) draw(binder, objectId);
                               });
    stats.apiDrawCalls = drawCalls;
}

// GPU path, early pass. The early cull (recorded before vkCmdBeginRendering) already wrote the compacted opaque records
// and run counters; see GpuCuller. Stats come from the shader's counters instead of being counted here
// (recordGpuCulling).
void VulkanEngine::drawGeometryGpuCulled(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    uint32_t apiDrawCalls = 0;
    SurfaceBinder binder = surfaceBinder(cmd);
    recordOpaqueDraws(cmd, binder, drawExtent, [&](SurfaceBinder& binder) {
        apiDrawCalls += gpuCuller.drawOpaque(cmd, slot, gpuScene, binder, false);
    });
    stats.apiDrawCalls = apiDrawCalls;
}

// Guides and transparent surfaces come after every opaque draw, so late opaque surfaces cannot paint over them.
void VulkanEngine::drawLateGeometryGpuCulled(VkCommandBuffer cmd) {
    const uint32_t slot = getCurrentFrameSlot();
    uint32_t apiDrawCalls = 0;
    const VkDescriptorSet globalDescriptor = getCurrentFrame().globalDescriptor;
    SurfaceBinder binder = surfaceBinder(cmd);
    recordOpaqueDraws(cmd, binder, drawExtent, [&](SurfaceBinder& binder) {
        apiDrawCalls += gpuCuller.drawOpaque(cmd, slot, gpuScene, binder, true);
    });
    recordGuidesAndTransparent(
        cmd, binder, globalDescriptor, editorGuides, sceneData.viewproj, drawExtent,
        [&](SurfaceBinder& binder) { apiDrawCalls += gpuCuller.drawTransparent(cmd, slot, binder); });
    stats.apiDrawCalls += apiDrawCalls;
}

void VulkanEngine::run(Camera& camera) {
    auto start = std::chrono::steady_clock::now();
    if (resizeRequested && !resizeSwapchain()) {
        return;
    }
    // UI gizmos need this frame's projection, including immediately after resize.
    drawExtent.height =
        static_cast<uint32_t>(std::min(swapchainExtent.height, drawImage.imageExtent.height) * renderScale);
    drawExtent.width =
        static_cast<uint32_t>(std::min(swapchainExtent.width, drawImage.imageExtent.width) * renderScale);
    if (drawExtent.width == 0 || drawExtent.height == 0) return;
    sceneData.proj = glm::perspective(glm::radians(cameraFovYDegrees),
                                      static_cast<float>(drawExtent.width) / static_cast<float>(drawExtent.height),
                                      cameraFarPlane, cameraNearPlane);
    sceneData.proj[1][1] *= -1;
    assetStreamer.update();
    handleImGui(camera);

    updateScene(camera.getViewMatrix());

    draw();

    auto end = std::chrono::steady_clock::now();
    auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - start);

    stats.frametime = elapsed.count() / 1000.f;
}

void VulkanEngine::updateScene(const glm::mat4& viewMatrix) {
    sceneData.view = viewMatrix;
    sceneData.viewproj = sceneData.proj * viewMatrix;
    sceneData.clusterParams = glm::vec4(drawExtent.width, drawExtent.height, cameraNearPlane, cameraFarPlane);
    const auto frustumPlanes = learning::extractFrustumPlanes(sceneData.viewproj);
    for (size_t i = 0; i < frustumPlanes.size(); i++) {
        sceneData.frustumPlanes[i] = glm::vec4(frustumPlanes[i].inwardNormal, frustumPlanes[i].offset);
    }
    gatherLights();
    updateShadowCascades();
}

FrameData& VulkanEngine::getCurrentFrame() { return frames[frameNumber % FRAME_OVERLAP]; }

void VulkanEngine::initVulkan(bool validation) {
    vkb::InstanceBuilder builder;

    // make the vulkan instance, with basic debug features
    auto inst_ret = builder.set_app_name("Example Vulkan Application")
                        .request_validation_layers(validation)
                        .set_debug_callback(onDebugMessage)
                        .set_debug_callback_user_data_pointer(&validationErrors)
                        .require_api_version(1, 3, 0)
                        .enable_extension(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)
                        .enable_extension(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);

    // Enable enhanced validation features when validation layers are active
    // Best practices validation warns about non-optimal Vulkan usage patterns
    // Synchronization validation catches synchronization errors and over-broad barriers
    if (validation) {
        inst_ret.add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT)
            .add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
        // VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT is optional but expensive
        // Also catch missing barriers after shader writes. vk-bootstrap cannot pass layer settings, but the layer reads
        // this.
        SDL_setenv("VK_KHRONOS_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC", "1", 0);
    }

    auto instance_result = inst_ret.build();
    if (!instance_result) {
        throw std::runtime_error("Cannot create a Vulkan instance: " + instance_result.error().message());
    }

    vkb::Instance vkb_inst = instance_result.value();

    // grab the instance
    instance = vkb_inst.instance;
    debug_messenger = vkb_inst.debug_messenger;

    SDL_Vulkan_CreateSurface(window, instance, &surface);

    VkPhysicalDeviceVulkan13Features features13{};
    features13.dynamicRendering = true;
    features13.synchronization2 = true;
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

    VkPhysicalDeviceVulkan12Features features12{};
    features12.bufferDeviceAddress = true;
    features12.descriptorIndexing = true;
    features12.descriptorBindingPartiallyBound = true;
    features12.descriptorBindingSampledImageUpdateAfterBind = true;
    features12.runtimeDescriptorArray = true;
    features12.timelineSemaphore = true;
    features12.drawIndirectCount = true;
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

    VkPhysicalDeviceVulkan11Features features11{};
    features11.shaderDrawParameters = true;
    features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;

    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenanceFeatures{};
    maintenanceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
    maintenanceFeatures.swapchainMaintenance1 = VK_TRUE;

    // use vkbootstrap to select a gpu.
    // We want a gpu that can write to the SDL surface and supports vulkan 1.2
    vkb::PhysicalDeviceSelector selector{vkb_inst};
    VkPhysicalDeviceFeatures requiredFeatures{};
    // Indirect draws carry the object slot in firstInstance.
    requiredFeatures.drawIndirectFirstInstance = VK_TRUE;
    // One vkCmdDrawIndexedIndirect submits a run of records.
    requiredFeatures.multiDrawIndirect = VK_TRUE;
    // The depth pyramid indexes its mip array with a push constant.
    requiredFeatures.shaderStorageImageArrayDynamicIndexing = VK_TRUE;
    auto deviceResult = selector.set_minimum_version(1, 3)
                            .set_required_features(requiredFeatures)
                            .set_required_features_13(features13)
                            .set_required_features_12(features12)
                            .set_required_features_11(features11)
                            .set_surface(surface)
                            .add_required_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
                            .add_required_extension(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
                            .add_required_extension_features(maintenanceFeatures)
                            .select();
    if (!deviceResult) {
        throw std::runtime_error("No GPU has the required Vulkan features: " + deviceResult.error().message());
    }
    vkb::PhysicalDevice physicalDevice = deviceResult.value();

    VkPhysicalDeviceFeatures features{};
    features.samplerAnisotropy = VK_TRUE;
    bool anisotropySupported = physicalDevice.enable_features_if_present(features);
    maxSamplerAnisotropy =
        anisotropySupported ? std::min(16.f, physicalDevice.properties.limits.maxSamplerAnisotropy) : 0.f;
    VkPhysicalDeviceFeatures lineFeatures{};
    lineFeatures.fillModeNonSolid = VK_TRUE;
    wireframeSupported = physicalDevice.enable_features_if_present(lineFeatures);

    // create the final vulkan device

    vkb::DeviceBuilder deviceBuilder{physicalDevice};
    vkb::Device vkbDevice = deviceBuilder.build().value();
    // Get the VkDevice handle used in the rest of a vulkan application
    device = vkbDevice.device;
    chosenGPU = physicalDevice.physical_device;

    vkCmdPushDescriptorSetKHR = (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetKHR");

    // use vkbootstrap to get a Graphics queue
    graphicsQueue = vkbDevice.get_queue(vkb::QueueType::graphics).value();

    graphicsQueueFamily = vkbDevice.get_queue_index(vkb::QueueType::graphics).value();

    gpuProfiler.init(instance, device, chosenGPU, graphicsQueueFamily, FRAME_OVERLAP);

    // initialize the memory allocator
    VmaAllocatorCreateInfo allocatorInfo = {};
    allocatorInfo.physicalDevice = chosenGPU;
    allocatorInfo.device = device;
    allocatorInfo.instance = instance;
    allocatorInfo.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    vmaCreateAllocator(&allocatorInfo, &allocator);
    vkutil::setDeletionQueue(&deletionQueue);

    uploadContext.device = device;
    uploadContext.allocator = allocator;
    uploadContext.queue = graphicsQueue;
}

void VulkanEngine::initSwapchain() {
    while (!createSwapchain()) {
        SDL_Event event;
        if (SDL_WaitEventTimeout(&event, 100) && event.type == SDL_QUIT)
            throw std::runtime_error("Window closed before swapchain initialization");
    }
    createRenderTargets(swapchainExtent);
}

void VulkanEngine::createRenderTargets(VkExtent2D extent) {
    VkExtent3D size = {extent.width, extent.height, 1};

    drawImage = vkutil::createImage(device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT,
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false);

    depthImage = vkutil::createImage(device, allocator, size, VK_FORMAT_D32_SFLOAT,
                                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false);

    postProcessingImage = vkutil::createImage(
        device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT,
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, false);
    bloomPass.resize(device, allocator, extent);
    depthPyramidPass.resize(device, allocator, extent);
}

bool VulkanEngine::createSwapchain() {
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) return false;
    int width = 0, height = 0;
    SDL_Vulkan_GetDrawableSize(window, &width, &height);
    if (width <= 0 || height <= 0) return false;

    vkb::SwapchainBuilder swapchainBuilder{chosenGPU, device, surface};

    swapchainImageFormat = VK_FORMAT_B8G8R8A8_UNORM;

    uint32_t modeCount = 0;
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(chosenGPU, surface, &modeCount, nullptr));
    std::vector<VkPresentModeKHR> supportedModes(modeCount);
    VK_CHECK(vkGetPhysicalDeviceSurfacePresentModesKHR(chosenGPU, surface, &modeCount, supportedModes.data()));
    supportedModes.resize(modeCount);
    if (std::find(supportedModes.begin(), supportedModes.end(), presentMode) == supportedModes.end()) {
        presentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    // Mode changes recreate the swapchain, so only this creation's mode is needed.
    VkSwapchainPresentModesCreateInfoEXT modesInfo{};
    modesInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_MODES_CREATE_INFO_EXT;
    modesInfo.presentModeCount = 1;
    modesInfo.pPresentModes = &presentMode;

    auto swapchainResult = swapchainBuilder
                               //.use_default_format_selection()
                               .set_desired_format(VkSurfaceFormatKHR{.format = swapchainImageFormat,
                                                                      .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
                               .set_desired_present_mode(presentMode)
                               .set_desired_extent(width, height)
                               .add_image_usage_flags(VK_IMAGE_USAGE_TRANSFER_DST_BIT)
                               .add_pNext(&modesInfo)
                               .build();
    if (!swapchainResult) {
        if (swapchainResult.vk_result() == VK_ERROR_OUT_OF_DATE_KHR) return false;
        throw std::runtime_error("Failed to create swapchain: " + swapchainResult.error().message());
    }
    vkb::Swapchain vkbSwapchain = swapchainResult.value();

    swapchainExtent = vkbSwapchain.extent;
    windowExtent = swapchainExtent;
    // store swapchain and its related images
    swapchain = vkbSwapchain.swapchain;
    swapchainImages = vkbSwapchain.get_images().value();
    swapchainImageViews = vkbSwapchain.get_image_views().value();
    swapchainImageInitialized.assign(swapchainImages.size(), false);

    VkSemaphoreCreateInfo semaphoreCreateInfo = vkinit::semaphoreCreateInfo();
    swapchainRenderSemaphores.resize(swapchainImages.size());
    swapchainPresentFences.resize(swapchainImages.size());
    swapchainPresentPending.assign(swapchainImages.size(), false);
    VkFenceCreateInfo fenceCreateInfo{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (size_t i = 0; i < swapchainRenderSemaphores.size(); i++) {
        VK_CHECK(vkCreateSemaphore(device, &semaphoreCreateInfo, nullptr, &swapchainRenderSemaphores[i]));
        VK_CHECK(vkCreateFence(device, &fenceCreateInfo, nullptr, &swapchainPresentFences[i]));
    }
    return true;
}
void VulkanEngine::destroySwapchain() {
    // Graphics completion alone does not retire presentation's semaphore/image use.
    // Callers first wait for rendering; these fences cover every past present.
    for (size_t i = 0; i < swapchainPresentFences.size(); i++) {
        if (swapchainPresentPending[i]) {
            VK_CHECK(vkWaitForFences(device, 1, &swapchainPresentFences[i], VK_TRUE, UINT64_MAX));
        }
        vkDestroyFence(device, swapchainPresentFences[i], nullptr);
    }
    swapchainPresentFences.clear();
    swapchainPresentPending.clear();
    for (size_t i = 0; i < swapchainRenderSemaphores.size(); i++) {
        if (swapchainRenderSemaphores[i] != VK_NULL_HANDLE) {
            vkDestroySemaphore(device, swapchainRenderSemaphores[i], nullptr);
        }
    }
    swapchainRenderSemaphores.clear();
    swapchainImageInitialized.clear();

    // destroy swapchain resources
    for (int i = 0; i < swapchainImageViews.size(); i++) {
        vkDestroyImageView(device, swapchainImageViews[i], nullptr);
    }
    swapchainImageViews.clear();
    swapchainImages.clear();
    vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
}

bool VulkanEngine::resizeSwapchain() {
    resizeRequested = true;
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) return false;

    int width = 0, height = 0;
    SDL_Vulkan_GetDrawableSize(window, &width, &height);
    if (width <= 0 || height <= 0) return false;

    if (timelineValue > 0) {
        VkSemaphoreWaitInfo waitInfo{};
        waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        waitInfo.semaphoreCount = 1;
        waitInfo.pSemaphores = &timelineSemaphore;
        waitInfo.pValues = &timelineValue;
        VK_CHECK(vkWaitSemaphores(device, &waitInfo, UINT64_MAX));
    }

    // SDL can retain a nonzero window size while the Vulkan surface is minimized.
    // Check after waiting, before retiring any existing presentation resources.
    VkSurfaceCapabilitiesKHR capabilities{};
    VK_CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(chosenGPU, surface, &capabilities));
    if (capabilities.currentExtent.width == 0 || capabilities.currentExtent.height == 0 ||
        capabilities.maxImageExtent.width == 0 || capabilities.maxImageExtent.height == 0)
        return false;

    destroySwapchain();
    // The surface can change again inside the builder. A deferred creation leaves
    // a null swapchain and the resize request pending; run() must skip this frame.
    if (!createSwapchain()) return false;

    createRenderTargets(swapchainExtent);
    resizeRequested = false;
    return true;
}

void VulkanEngine::initCommands() {
    // create a command pool for commands submitted to the graphics queue.
    // we also want the pool to allow for resetting of individual command buffers
    VkCommandPoolCreateInfo commandPoolInfo =
        vkinit::commandPoolCreateInfo(graphicsQueueFamily, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);

    for (int i = 0; i < FRAME_OVERLAP; i++) {
        VK_CHECK(vkCreateCommandPool(device, &commandPoolInfo, nullptr, &frames[i].commandPool));

        // allocate the default command buffer that we will use for rendering
        VkCommandBufferAllocateInfo cmdAllocInfo = vkinit::commandBufferAllocateInfo(frames[i].commandPool, 1);

        VK_CHECK(vkAllocateCommandBuffers(device, &cmdAllocInfo, &frames[i].mainCommandBuffer));
    }

    VK_CHECK(vkCreateCommandPool(device, &commandPoolInfo, nullptr, &uploadContext.commandPool));

    // allocate the default command buffer that we will use for rendering
    VkCommandBufferAllocateInfo cmdAllocInfo = vkinit::commandBufferAllocateInfo(uploadContext.commandPool, 1);

    VK_CHECK(vkAllocateCommandBuffers(device, &cmdAllocInfo, &uploadContext.commandBuffer));
}

void VulkanEngine::initSyncStructures() {
    // create syncronization structures
    // one fence to control when the gpu has finished rendering the frame,
    // and 2 semaphores to syncronize rendering with swapchain
    // we want the fence to start signalled so we can wait on it on the first
    // frame
    VkFenceCreateInfo fenceCreateInfo = vkinit::fenceCreateInfo(VK_FENCE_CREATE_SIGNALED_BIT);
    VK_CHECK(vkCreateFence(device, &fenceCreateInfo, nullptr, &uploadContext.fence));

    VkSemaphoreTypeCreateInfo timelineCreateInfo{};
    timelineCreateInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    timelineCreateInfo.pNext = nullptr;
    timelineCreateInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineCreateInfo.initialValue = 0;

    VkSemaphoreCreateInfo semaphoreCreateInfo = vkinit::semaphoreCreateInfo();
    semaphoreCreateInfo.pNext = &timelineCreateInfo;

    VK_CHECK(vkCreateSemaphore(device, &semaphoreCreateInfo, nullptr, &timelineSemaphore));

    semaphoreCreateInfo.pNext = nullptr;

    for (int i = 0; i < FRAME_OVERLAP; i++) {
        VK_CHECK(vkCreateSemaphore(device, &semaphoreCreateInfo, nullptr, &frames[i].swapchainSemaphore));
    }
}

void VulkanEngine::initImGui() {
    // 1: create descriptor pool for IMGUI
    //  the size of the pool is very oversize, but it's copied from imgui demo
    //  itself.
    VkDescriptorPoolSize pool_sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLER, 1000},
                                         {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1000},
                                         {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1000},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1000},
                                         {VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1000},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1000},
                                         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1000},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1000},
                                         {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1000},
                                         {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1000},
                                         {VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1000}};

    VkDescriptorPoolCreateInfo pool_info = {};
    pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    pool_info.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    pool_info.maxSets = 1000;
    pool_info.poolSizeCount = (uint32_t)std::size(pool_sizes);
    pool_info.pPoolSizes = pool_sizes;

    VK_CHECK(vkCreateDescriptorPool(device, &pool_info, nullptr, &imguiPool));

    // 2: initialize imgui library

    // this initializes the core structures of imgui
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.ConfigFlags ^= ImGuiConfigFlags_IsSRGB;

    const auto fontPath = vkutil::runtimePath(editorFontFile).string();
    io.FontDefault = io.Fonts->AddFontFromFileTTF(fontPath.c_str(), editorFontSize);
    if (!io.FontDefault) {
        throw std::runtime_error("Failed to load editor font: " + fontPath);
    }
    ImGui::GetStyle().FontSizeBase = editorFontSize;

    // Scale fonts and widget metrics to the monitor's DPI. Fonts are re-rasterized at the
    // scaled size (ImGui 1.92 dynamic fonts), so text stays sharp instead of being stretched.
    const float dpiScale = ImGui_ImplSDL2_GetContentScaleForWindow(window);
    if (dpiScale > 0.0f) {
        ImGui::GetStyle().ScaleAllSizes(dpiScale);
        ImGui::GetStyle().FontScaleDpi = dpiScale;
    }
    // Keep following the monitor if the window is dragged to a display with a different scale.
    io.ConfigDpiScaleFonts = true;

    // this initializes imgui for SDL
    ImGui_ImplSDL2_InitForVulkan(window);

    // this initializes imgui for Vulkan
    ImGui_ImplVulkan_InitInfo init_info = {};
    init_info.Instance = instance;
    init_info.PhysicalDevice = chosenGPU;
    init_info.Device = device;
    init_info.Queue = graphicsQueue;
    init_info.DescriptorPool = imguiPool;
    init_info.MinImageCount = 3;
    init_info.ImageCount = 3;
    init_info.UseDynamicRendering = true;

    // dynamic rendering parameters for imgui to use
    init_info.PipelineRenderingCreateInfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    init_info.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    init_info.PipelineRenderingCreateInfo.pColorAttachmentFormats = &swapchainImageFormat;

    init_info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

    ImGui_ImplVulkan_Init(&init_info);
}

void VulkanEngine::initPipelines() {
    // COMPUTE PIPELINES
    initPostProcessPipeline();
    bloomPass.init(device, vkCmdPushDescriptorSetKHR);
    depthPyramidPass.init(device, vkCmdPushDescriptorSetKHR);

    meshPipelines.buildPipelines(this);
    editorGuides.init(device, gpuSceneDataDescriptorLayout, drawImage.imageFormat, depthImage.imageFormat);
    initShadowResources();
}

void VulkanEngine::initDescriptors() {
    // Descriptor pool for every set below. Sets and their descriptors:
    //   global, per frame slot:        2 sets x (1 uniform buffer, MAX_GLOBAL_TEXTURES samplers, 2 storage buffers)
    //   cull (GpuCuller), per slot:    2 sets x (9 storage buffers, 1 uniform buffer, 1 sampled image)
    // = 4 sets, 4 uniform buffers, 22 storage buffers, 2 sampled images, 2 * MAX_GLOBAL_TEXTURES samplers.
    // Ratios are descriptors per maxSets, rounded up from those totals (10 sets leave headroom).
    constexpr uint32_t maxSets = 10;
    std::vector<DescriptorAllocator::PoolSizeRatio> sizes = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, float(FRAME_OVERLAP * MAX_GLOBAL_TEXTURES) / maxSets},
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, float(FRAME_OVERLAP) / maxSets},
    };

    globalDescriptorAllocator.initPool(device, maxSets, sizes);

    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        builder.addBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_GLOBAL_TEXTURES);  // Global texture array
        builder.addBinding(GLOBAL_BINDING_OBJECTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);   // Per-surface object data
        builder.addBinding(GLOBAL_BINDING_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);    // Scene lights
        builder.addBinding(GLOBAL_BINDING_CLUSTERS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);  // Light list per cluster

        // textures can be added while the other frame is still in flight
        VkDescriptorBindingFlags bindFlags[5] = {
            0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0, 0, 0};
        VkDescriptorSetLayoutBindingFlagsCreateInfo extendedInfo = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        extendedInfo.bindingCount = 5;
        extendedInfo.pBindingFlags = bindFlags;

        gpuSceneDataDescriptorLayout = builder.build(
            device, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
            &extendedInfo, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT);
    }

    std::array<VkBuffer, FRAME_OVERLAP> sceneUniforms;
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        frames[i].globalDescriptor = globalDescriptorAllocator.allocate(device, gpuSceneDataDescriptorLayout);
        frames[i].sceneDataBuffer = vkutil::createBuffer(allocator, sizeof(GPUSceneData),
                                                         VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        vkutil::writeBuffer(device, frames[i].globalDescriptor, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                            frames[i].sceneDataBuffer.buffer, sizeof(GPUSceneData));
        sceneUniforms[i] = frames[i].sceneDataBuffer.buffer;
        frames[i].lightBuffer = vkutil::createBuffer(allocator, sizeof(GPULight) * MAX_SCENE_LIGHTS,
                                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        vkutil::writeBuffer(device, frames[i].globalDescriptor, GLOBAL_BINDING_LIGHTS,
                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, frames[i].lightBuffer.buffer);
        frames[i].clusterBuffer =
            vkutil::createBuffer(allocator, sizeof(GPUCluster) * CLUSTER_COUNT, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        vkutil::writeBuffer(device, frames[i].globalDescriptor, GLOBAL_BINDING_CLUSTERS,
                            VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, frames[i].clusterBuffer.buffer);
    }

    // The cull descriptor sets come from the pool above, so the culler is created after it. The scene is built (and the
    // culler's buffers and descriptors written) by the first updateScene.
    gpuScene.init(allocator);
    gpuCuller.init(device, allocator, globalDescriptorAllocator, sceneUniforms);
    clusterCullPass.init(device, gpuSceneDataDescriptorLayout);
}

void MeshPipelines::buildPipelines(VulkanEngine* engine) {
    VkShaderModule meshFragShader;
    if (!vkutil::loadShaderModule("basic.frag", engine->device, &meshFragShader)) {
        fmt::println("Error when building the triangle fragment shader module");
        abort();
    }

    VkShaderModule meshVertexShader;
    if (!vkutil::loadShaderModule("basic.vert", engine->device, &meshVertexShader)) {
        fmt::println("Error when building the triangle vertex shader module");
        abort();
    }

    VkDescriptorSetLayout layouts[] = {engine->gpuSceneDataDescriptorLayout};

    VkPipelineLayoutCreateInfo mesh_layout_info = vkinit::pipelineLayoutCreateInfo();
    mesh_layout_info.setLayoutCount = 1;
    mesh_layout_info.pSetLayouts = layouts;

    VkPipelineLayout newLayout;
    VK_CHECK(vkCreatePipelineLayout(engine->device, &mesh_layout_info, nullptr, &newLayout));

    // build the stage-create-info for both vertex and fragment stages. This lets
    // the pipeline know the shader modules per stage
    PipelineBuilder pipelineBuilder;

    pipelineBuilder.setShaders(meshVertexShader, meshFragShader);

    pipelineBuilder.setInputTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);

    pipelineBuilder.setPolygonMode(VK_POLYGON_MODE_FILL);

    // NOTE: cull mode, front face, depth test/write/compare are now dynamic state
    // and will be set per-pass in drawGeometry() via vkCmdSet* calls.

    pipelineBuilder.setMultisamplingNone();

    pipelineBuilder.disableBlending();

    // render format
    pipelineBuilder.setColorAttachmentFormat(engine->drawImage.imageFormat);
    pipelineBuilder.setDepthFormat(engine->depthImage.imageFormat);

    // use the triangle layout we created
    pipelineBuilder.pipelineLayout = newLayout;

    // finally build the pipeline
    const VkPipeline opaquePipeline = pipelineBuilder.buildPipeline(engine->device);

    if (engine->wireframeSupported) {
        pipelineBuilder.setPolygonMode(VK_POLYGON_MODE_LINE);
        wireframe = pipelineBuilder.buildPipeline(engine->device);
        pipelineBuilder.setPolygonMode(VK_POLYGON_MODE_FILL);
    }

    pipelineBuilder.enableBlendingAlphaBlend();
    const VkPipeline blendedPipeline = pipelineBuilder.buildPipeline(engine->device);

    opaque = {opaquePipeline, newLayout, VK_CULL_MODE_BACK_BIT};
    opaqueTwoSided = {opaquePipeline, newLayout, VK_CULL_MODE_NONE};
    blended = {blendedPipeline, newLayout, VK_CULL_MODE_BACK_BIT};
    blendedTwoSided = {blendedPipeline, newLayout, VK_CULL_MODE_NONE};

    vkDestroyShaderModule(engine->device, meshFragShader, nullptr);
    vkDestroyShaderModule(engine->device, meshVertexShader, nullptr);
}

void VulkanEngine::initPostProcessPipeline() {
    // Pushed per dispatch: the HDR draw image, the tonemapped output, and the bloom image.
    DescriptorLayoutBuilder builder;
    builder.addBinding(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    builder.addBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    builder.addBinding(2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER);
    postProcessImageLayout = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT, nullptr,
                                           VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);

    VkPipelineLayoutCreateInfo pipelineLayoutInfo = vkinit::pipelineLayoutCreateInfo();
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &postProcessImageLayout;
    VkPushConstantRange tonemapRange{};
    tonemapRange.offset = 0;
    tonemapRange.size = sizeof(GPUTonemapPushConstants);
    tonemapRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pipelineLayoutInfo.pPushConstantRanges = &tonemapRange;
    pipelineLayoutInfo.pushConstantRangeCount = 1;

    VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &postProcessPipelineLayout));

    postProcessPipeline = vkutil::createComputePipeline(device, "post_process.comp", postProcessPipelineLayout);
}

void VulkanEngine::handleImGui(Camera& camera) {
    // imgui new frame
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL2_NewFrame();

    ImGui::NewFrame();

    Editor::handleUi(this, camera);

    ImGui::Render();
}

void MeshPipelines::clearResources(VkDevice device) {
    // The two-sided variants and the layout are shared; destroy each handle once. Null handles are ignored.
    vkDestroyPipeline(device, opaque.pipeline, nullptr);
    vkDestroyPipeline(device, blended.pipeline, nullptr);
    vkDestroyPipeline(device, wireframe, nullptr);
    vkDestroyPipelineLayout(device, opaque.layout, nullptr);
    *this = {};
}

VkSampler VulkanEngine::materialSampler(const SamplerDesc& desc) {
    if (desc == SamplerDesc{}) return defaultSamplerLinear;
    const auto [entry, added] = materialSamplers.try_emplace(desc, VK_NULL_HANDLE);
    if (added) {
        VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        info.magFilter = desc.magFilter;
        info.minFilter = desc.minFilter;
        info.mipmapMode = desc.mipmapMode;
        info.addressModeU = desc.addressU;
        info.addressModeV = desc.addressV;
        // 0.25 with a nearest mip mode reads only the top level and still tells magnification from minification.
        info.maxLod = desc.mipmapped ? VK_LOD_CLAMP_NONE : 0.25f;
        if (desc.mipmapped) vkutil::applyAnisotropy(info, maxSamplerAnisotropy);
        VK_CHECK(vkCreateSampler(device, &info, nullptr, &entry->second));
    }
    return entry->second;
}

void VulkanEngine::writeGlobalTexture(VkDescriptorSet set, int slot, VkImageView view, VkSampler sampler) {
    VkDescriptorImageInfo imageInfo{};
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imageInfo.imageView = view;
    imageInfo.sampler = sampler;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set;
    write.dstBinding = 1;
    write.dstArrayElement = slot;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.descriptorCount = 1;
    write.pImageInfo = &imageInfo;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

int VulkanEngine::addGlobalTexture(VkImageView view, VkSampler sampler) {
    auto existing = globalTextureSlots.find({view, sampler});
    if (existing != globalTextureSlots.end()) {
        return existing->second;
    }
    const int index = reserveGlobalTexture(view, sampler);
    globalTextureSlots[{view, sampler}] = index;
    return index;
}

uint64_t VulkanEngine::completedTimelineValue() const {
    uint64_t value = 0;
    VK_CHECK(vkGetSemaphoreCounterValue(device, timelineSemaphore, &value));
    return value;
}

int VulkanEngine::reserveGlobalTexture(VkImageView placeholder, VkSampler sampler) {
    const std::optional<int> slot = textureSlots.reserve(completedTimelineValue());
    if (!slot) {
        fmt::println("Global texture array is full ({} slots)", MAX_GLOBAL_TEXTURES);
        abort();
    }
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        writeGlobalTexture(frames[i].globalDescriptor, *slot, placeholder, sampler);
    }
    return *slot;
}

void VulkanEngine::retargetGlobalTexture(int slot, VkImageView view, VkSampler sampler) {
    // The current slot's previous submit has finished (beginFrame waited), so it can be rewritten now.
    const uint32_t current = getCurrentFrameSlot();
    writeGlobalTexture(frames[current].globalDescriptor, slot, view, sampler);
    // Other slots may still be in flight; they pick the write up when their frame begins.
    for (uint32_t s = 0; s < FRAME_OVERLAP; s++) {
        if (s != current) pendingTextureWrites[s].push_back({slot, view, sampler});
    }
}

void VulkanEngine::applyPendingTextureWrites(uint32_t slot) {
    for (const PendingTextureWrite& write : pendingTextureWrites[slot]) {
        writeGlobalTexture(frames[slot].globalDescriptor, write.slot, write.view, write.sampler);
    }
    pendingTextureWrites[slot].clear();
}

void VulkanEngine::releaseGlobalTexture(int slot) {
    // A queued write would later put the old view over the slot's next owner.
    for (auto& pending : pendingTextureWrites) {
        std::erase_if(pending, [slot](const PendingTextureWrite& write) { return write.slot == slot; });
    }
    // Leave the descriptor untouched: submitted draws may still sample it.
    textureSlots.release(slot, timelineValue + 1);
}
