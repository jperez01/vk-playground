#include "vk_engine.h"

#include "vk_images.h"
#include "vk_descriptors.h"
#include "upload_batch.h"
#include "surface_binder.h"
#include "runtime_paths.h"
#include "rendering_math.h"
#include "runtime_shader_files.h"
#include <algorithm>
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

#ifdef NDEBUG
constexpr bool bUseValidationLayers = false;
#else
constexpr bool bUseValidationLayers = true;
#endif

namespace {
constexpr const char* editorFontFile = "fonts/NotoSans-Regular.ttf";
constexpr float editorFontSize = 18.0f;

// The camera projection is reverse-Z: it is built with near and far swapped (see VulkanEngine::run).
constexpr float cameraFovYDegrees = 70.f;
constexpr float cameraNearPlane = 0.1f;
constexpr float cameraFarPlane = 10000.f;
// The first shadow cascade starts at shadow distance / this, so cascade resolution is not spent on the first centimeters.
constexpr float shadowNearDivisor = 400.f;
}

void VulkanEngine::init()
{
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

    SDL_WindowFlags window_flags = (SDL_WindowFlags)(SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI);

    // Open at ~80% of the primary display's usable area (excludes taskbar) instead of a fixed 720p.
    SDL_Rect usableBounds;
    if (SDL_GetDisplayUsableBounds(0, &usableBounds) == 0 && usableBounds.w > 0 && usableBounds.h > 0) {
        windowExtent.width = std::max<uint32_t>(1280, static_cast<uint32_t>(usableBounds.w * 0.8f));
        windowExtent.height = std::max<uint32_t>(720, static_cast<uint32_t>(usableBounds.h * 0.8f));
    }

    window = SDL_CreateWindow("Vulkan Engine", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, windowExtent.width,
        windowExtent.height, window_flags);
    SDL_SetWindowMinimumSize(window, 640, 480);

    initVulkan();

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

	//3 default textures, white, grey, black. 1 pixel each
	uint32_t white = glm::packUnorm4x8(glm::vec4(1, 1, 1, 1));
	whiteImage = batch.uploadImage((void*)&white, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);

	uint32_t grey = glm::packUnorm4x8(glm::vec4(0.66f, 0.66f, 0.66f, 1));
	greyImage = batch.uploadImage((void*)&grey, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);

	uint32_t flatNormal = glm::packUnorm4x8(glm::vec4(0.5f, 0.5f, 1.f, 1.f));
	flatNormalImage = batch.uploadImage((void*)&flatNormal, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);

	// occlusion 1, roughness 1, metal 0
	uint32_t neutralOrm = glm::packUnorm4x8(glm::vec4(1.f, 1.f, 0.f, 1.f));
	neutralOrmImage = batch.uploadImage((void*)&neutralOrm, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);

	uint32_t black = glm::packUnorm4x8(glm::vec4(0, 0, 0, 0));
	blackImage = batch.uploadImage((void*)&black, VkExtent3D{ 1, 1, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);

	//checkerboard image
	uint32_t magenta = glm::packUnorm4x8(glm::vec4(1, 0, 1, 1));
	std::array<uint32_t, 16 * 16 > pixels; //for 16x16 checkerboard texture
	for (int x = 0; x < 16; x++) {
		for (int y = 0; y < 16; y++) {
			pixels[y * 16 + x] = ((x % 2) ^ (y % 2)) ? magenta : black;
		}
	}

	errorCheckerboardImage = batch.uploadImage(pixels.data(), VkExtent3D{ 16, 16, 1 }, VK_FORMAT_R8G8B8A8_UNORM,
		VK_IMAGE_USAGE_SAMPLED_BIT, false);
	batch.submitAndWait();

	VkSamplerCreateInfo sampl = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };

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

void VulkanEngine::cleanup()
{
    // make sure the gpu has stopped doing its things
    assetStreamer.shutdown();
    vkDeviceWaitIdle(device);

	meshPipelines.clearResources(device);
    editorGuides.cleanup(device);
	
	// Explicitly clear global resources so their RAII destructors fire before the device is destroyed
	drawImage = {};
	depthImage = {};
	for (auto& shadowMap : shadowMaps) shadowMap = {};
	destroyBloomTargets();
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

	for (auto& effect : backgroundEffects) {
		vkDestroyPipeline(device, effect.pipeline, nullptr);
	}
	vkDestroyPipelineLayout(device, gradientPipelineLayout, nullptr);

	vkDestroyPipeline(device, postProcessPipeline, nullptr);
	vkDestroyPipelineLayout(device, postProcessPipelineLayout, nullptr);
	vkDestroyPipeline(device, shadowPipeline, nullptr);
	vkDestroyPipelineLayout(device, shadowPipelineLayout, nullptr);
	vkDestroyPipeline(device, bloomPipeline, nullptr);
	vkDestroyPipelineLayout(device, bloomPipelineLayout, nullptr);
	vkDestroyDescriptorSetLayout(device, bloomDescriptorLayout, nullptr);
	vkDestroySampler(device, bloomSampler, nullptr);

	vkDestroyDescriptorPool(device, globalDescriptorAllocator.pool, nullptr);
	vkDestroyDescriptorPool(device, imguiPool, nullptr);

	vkDestroyDescriptorSetLayout(device, drawImageDescriptorLayout, nullptr);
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

void VulkanEngine::initBackgroundPipelines()
{
	VkPipelineLayoutCreateInfo computeLayout{};
	computeLayout.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	computeLayout.pNext = nullptr;
	computeLayout.pSetLayouts = &drawImageDescriptorLayout;
	computeLayout.setLayoutCount = 1;

	VkPushConstantRange pushConstant{};
	pushConstant.offset = 0;
	pushConstant.size = sizeof(ComputePushConstants);
	pushConstant.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	computeLayout.pPushConstantRanges = &pushConstant;
	computeLayout.pushConstantRangeCount = 1;

	VK_CHECK(vkCreatePipelineLayout(device, &computeLayout, nullptr, &gradientPipelineLayout));

	ComputeEffect gradient{};
	gradient.layout = gradientPipelineLayout;
	gradient.name = "gradient";
	gradient.data = {};

	//default colors
	gradient.data.data1 = glm::vec4(1, 0, 0, 1);
	gradient.data.data2 = glm::vec4(0, 0, 1, 1);

	gradient.pipeline = vkutil::createComputePipeline(device, "gradient_color.comp", gradientPipelineLayout);

	ComputeEffect sky{};
	sky.layout = gradientPipelineLayout;
	sky.name = "sky";
	sky.data = {};
	//default sky parameters
	sky.data.data1 = glm::vec4(0.1, 0.2, 0.4, 0.97);

	sky.pipeline = vkutil::createComputePipeline(device, "sky.comp", gradientPipelineLayout);

	//add the 2 background effects into the array
	backgroundEffects.push_back(gradient);
	backgroundEffects.push_back(sky);
}


bool VulkanEngine::beginFrame(uint32_t& swapchainImageIndex)
{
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

	uint64_t completedValue = 0;
	VK_CHECK(vkGetSemaphoreCounterValue(device, timelineSemaphore, &completedValue));
	deletionQueue.collect(device, allocator, completedValue);
	applyPendingTextureWrites(slot);
	assetStreamer.retire(completedValue);

	VkResult e = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, getCurrentFrame().swapchainSemaphore, nullptr, &swapchainImageIndex);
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

VkCommandBuffer VulkanEngine::beginCommandBuffer()
{
	// the slot's previous submit has finished (waited in beginFrame), so the command buffer can be reset and re-recorded
	VkCommandBuffer cmd = getCurrentFrame().mainCommandBuffer;
	VK_CHECK(vkResetCommandBuffer(cmd, 0));

	// this command buffer is submitted exactly once per recording
	VkCommandBufferBeginInfo cmdBeginInfo = vkinit::commandBufferBeginInfo(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);

	VK_CHECK(vkBeginCommandBuffer(cmd, &cmdBeginInfo));
	gpuProfiler.reset(cmd, getCurrentFrameSlot());
	return cmd;
}

// Runs the background compute effect into the draw image.
void VulkanEngine::recordBackgroundPass(VkCommandBuffer cmd)
{
	ComputeEffect& effect = backgroundEffects[currentBackgroundEffect];
	const uint32_t slot = getCurrentFrameSlot();

	gpuProfiler.begin(cmd, slot, GpuPass::Background);

	// Discard contents, but order the previous frame's tonemap reads before reuse.
	vkutil::transitionImage(cmd, drawImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

	// bind the background compute pipeline
	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, effect.pipeline);

	// bind the descriptor set containing the draw image for the compute pipeline
	vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gradientPipelineLayout, 0, 1, &drawImageDescriptors, 0, nullptr);

	vkCmdPushConstants(cmd, gradientPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ComputePushConstants), &effect.data);
	// execute the compute pipeline dispatch. We are using 16x16 workgroup size so we need to divide by it
	vkCmdDispatch(cmd, (uint32_t)std::ceil(drawExtent.width / 16.0), (uint32_t)std::ceil(drawExtent.height / 16.0), 1);
	gpuProfiler.end(cmd, slot, GpuPass::Background);
}

// Renders the scene geometry into the draw image with depth.
void VulkanEngine::recordGeometryPass(VkCommandBuffer cmd)
{
	// The culling modes are different workloads: restart the window when the mode changes.
	if (cullMode != geometryRecordMode) {
		geometryRecordMode = cullMode;
		geometryRecordWindow.reset();
        // Pending GPU counters belong to the Gpu mode; drop them so they never publish after a mode switch.
        gpuCuller.discardPending();
        gpuProfiler.discardCullSamples();
	}
	const uint32_t slot = getCurrentFrameSlot();

    // Host writes of this frame's scene uniforms; the submission reads them.
    writeSceneData();

	gpuProfiler.begin(cmd, slot, GpuPass::Geometry);

	// Transfers into the object buffer must be recorded outside the rendering instance begun below.
	gpuScene.flushDirty(cmd, slot);
	recordShadowPass(cmd);

	std::chrono::steady_clock::duration prepareElapsed{};
	if (cullMode == CullMode::Gpu) {
		prepareElapsed = recordGpuCulling(cmd);
	}
	vkutil::transitionImage(
		cmd,
		depthImage.image,
		VK_IMAGE_LAYOUT_UNDEFINED,
		VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
		VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
		VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_IMAGE_ASPECT_DEPTH_BIT);
	vkutil::transitionImageForColorAttachment(cmd, drawImage.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

	VkClearValue clearValue{};
	clearValue.color = { {0.020f, 0.022f, 0.025f, 1.0f} };
	VkRenderingAttachmentInfo colorAttachment = vkinit::attachmentInfo(drawImage.imageView, &clearValue, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	VkRenderingAttachmentInfo depthAttachment = vkinit::depthAttachmentInfo(depthImage.imageView, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);

	VkRenderingInfo renderInfo = vkinit::renderingInfo(drawExtent, &colorAttachment, &depthAttachment);

	vkCmdBeginRendering(cmd, &renderInfo);
	auto start = std::chrono::steady_clock::now();
	if (cullMode == CullMode::Gpu) {
		drawGeometryGpuCulled(cmd);
	} else {
		drawGeometry(cmd);
	}

	auto end = std::chrono::steady_clock::now();
	const std::chrono::duration<float, std::milli> totalMs = (end - start) + prepareElapsed;

	geometryRecordWindow.push(totalMs.count());
	stats.geometryRecordTime = totalMs.count();
	stats.geometryRecordTimeAvg = geometryRecordWindow.mean();
	stats.geometryRecordTimeMax = geometryRecordWindow.max();
	stats.geometryRecordSamples = geometryRecordWindow.sampleCount();

	vkCmdEndRendering(cmd);
	gpuProfiler.end(cmd, slot, GpuPass::Geometry);
}

// Builds the bloom chain from the draw image: threshold and downsample through the mips, then upsample back up,
// adding each level into the next larger one. The result is bloom mip 0, sampled by the tonemap pass.
void VulkanEngine::recordBloomPass(VkCommandBuffer cmd)
{
	// The tonemap pass always binds the bloom image, so it is transitioned even when bloom is off.
	vkutil::transitionImage(cmd, bloomImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_SHADER_READ_BIT);
	if (!post.bloomActive()) return;

	std::array<VkExtent2D, kBloomMaxMips> valid{};
	valid[0] = { std::max(1u, drawExtent.width / 2), std::max(1u, drawExtent.height / 2) };
	for (uint32_t mip = 1; mip < bloomMipCount; mip++) {
		valid[mip] = { std::max(1u, valid[mip - 1].width / 2), std::max(1u, valid[mip - 1].height / 2) };
	}
	auto allocated = [&](uint32_t mip) {
		return VkExtent2D{ std::max(1u, bloomImage.imageExtent.width >> mip), std::max(1u, bloomImage.imageExtent.height >> mip) };
	};

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipeline);
	auto dispatch = [&](VkImageView source, VkExtent2D sourceValid, VkExtent2D sourceAllocated,
		VkImageView destination, VkExtent2D destinationValid, uint32_t mode) {
		GPUBloomPushConstants constants{};
		constants.srcScaleX = static_cast<float>(sourceValid.width) / static_cast<float>(sourceAllocated.width);
		constants.srcScaleY = static_cast<float>(sourceValid.height) / static_cast<float>(sourceAllocated.height);
		constants.dstWidth = destinationValid.width;
		constants.dstHeight = destinationValid.height;
		constants.threshold = post.bloomThreshold;
		constants.mode = mode;
		vkCmdPushConstants(cmd, bloomPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), &constants);

		VkDescriptorImageInfo sourceInfo{ .sampler = bloomSampler, .imageView = source, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
		VkDescriptorImageInfo destinationInfo{ .sampler = VK_NULL_HANDLE, .imageView = destination, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
		VkWriteDescriptorSet writes[2] = {};
		writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[0].dstBinding = 0;
		writes[0].descriptorCount = 1;
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[0].pImageInfo = &sourceInfo;
		writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[1].dstBinding = 1;
		writes[1].descriptorCount = 1;
		writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writes[1].pImageInfo = &destinationInfo;
		vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloomPipelineLayout, 0, 2, writes);
		vkCmdDispatch(cmd, (destinationValid.width + 7) / 8, (destinationValid.height + 7) / 8, 1);
		// Every dispatch reads what the previous one wrote.
		vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
	};

	dispatch(drawImage.imageView, drawExtent, VkExtent2D{ drawImage.imageExtent.width, drawImage.imageExtent.height },
		bloomViews[0], valid[0], BLOOM_MODE_PREFILTER);
	for (uint32_t mip = 1; mip < bloomMipCount; mip++) {
		dispatch(bloomViews[mip - 1], valid[mip - 1], allocated(mip - 1), bloomViews[mip], valid[mip], BLOOM_MODE_DOWN);
	}
	for (uint32_t mip = bloomMipCount - 1; mip-- > 0;) {
		dispatch(bloomViews[mip + 1], valid[mip + 1], allocated(mip + 1), bloomViews[mip], valid[mip], BLOOM_MODE_UP);
	}
}

// Tonemaps the draw image into the post processing image with a compute dispatch.
void VulkanEngine::recordTonemapPass(VkCommandBuffer cmd)
{
	const uint32_t slot = getCurrentFrameSlot();

	//transition the draw image and post processing image to GENERAL for compute
	gpuProfiler.begin(cmd, slot, GpuPass::Tonemap);
	vkutil::transitionImage(cmd, drawImage.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);

	vkutil::transitionImage(cmd, postProcessingImage.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
		VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT);

	recordBloomPass(cmd);

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipeline);
	GPUTonemapPushConstants tonemapConstants{};
	tonemapConstants.exposure = post.exposure;
	tonemapConstants.tonemapOperator = post.tonemapOperator;
	tonemapConstants.bloomIntensity = post.bloomActive() ? post.bloomIntensity : 0.f;
	// Bloom covers the draw extent at half size: uv = (texel + 0.5) * (valid bloom size / allocated size) / draw extent.
	tonemapConstants.bloomUvPerTexelX = static_cast<float>(std::max(1u, drawExtent.width / 2))
		/ static_cast<float>(bloomImage.imageExtent.width) / static_cast<float>(drawExtent.width);
	tonemapConstants.bloomUvPerTexelY = static_cast<float>(std::max(1u, drawExtent.height / 2))
		/ static_cast<float>(bloomImage.imageExtent.height) / static_cast<float>(drawExtent.height);
	vkCmdPushConstants(cmd, postProcessPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(tonemapConstants), &tonemapConstants);

	VkDescriptorImageInfo drawInfo{ .sampler = VK_NULL_HANDLE, .imageView = drawImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
	VkDescriptorImageInfo postInfo{ .sampler = VK_NULL_HANDLE, .imageView = postProcessingImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
	VkDescriptorImageInfo bloomInfo{ .sampler = bloomSampler, .imageView = bloomViews[0], .imageLayout = VK_IMAGE_LAYOUT_GENERAL };

	VkWriteDescriptorSet writes[3] = {};
	writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[0].dstBinding = 0;
	writes[0].descriptorCount = 1;
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	writes[0].pImageInfo = &drawInfo;

	writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[1].dstBinding = 1;
	writes[1].descriptorCount = 1;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	writes[1].pImageInfo = &postInfo;

	writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[2].dstBinding = 2;
	writes[2].descriptorCount = 1;
	writes[2].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[2].pImageInfo = &bloomInfo;

	vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipelineLayout, 0, 3, writes);

	vkCmdDispatch(cmd, (uint32_t)std::ceil(drawExtent.width / 16.0), (uint32_t)std::ceil(drawExtent.height / 16.0), 1);

	gpuProfiler.end(cmd, slot, GpuPass::Tonemap);
}

// Copies the post processing image into the swapchain image.
void VulkanEngine::recordBlitPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex)
{
	const uint32_t slot = getCurrentFrameSlot();

	//transition the post processing image and the swapchain image into their correct transfer layouts
	gpuProfiler.begin(cmd, slot, GpuPass::Blit);
	vkutil::transitionImage(cmd, postProcessingImage.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
		VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);

	VkImageLayout swapchainOldLayout = swapchainImageInitialized[swapchainImageIndex]
		? VK_IMAGE_LAYOUT_PRESENT_SRC_KHR
		: VK_IMAGE_LAYOUT_UNDEFINED;
	vkutil::transitionImage(
		cmd,
		swapchainImages[swapchainImageIndex],
		swapchainOldLayout,
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
		0,
		VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		VK_ACCESS_2_TRANSFER_WRITE_BIT);

	// execute a copy from the post processing image into the swapchain
	vkutil::copyImageToImage(cmd, postProcessingImage.image, swapchainImages[swapchainImageIndex], drawExtent,swapchainExtent);

	gpuProfiler.end(cmd, slot, GpuPass::Blit);
}

// Draws the ImGui overlay on top of the swapchain image.
void VulkanEngine::recordUiPass(VkCommandBuffer cmd, uint32_t swapchainImageIndex)
{
	const uint32_t slot = getCurrentFrameSlot();

	// set swapchain image layout to Attachment Optimal so we can draw it
	gpuProfiler.begin(cmd, slot, GpuPass::Ui);
	vkutil::transitionImage(
		cmd,
		swapchainImages[swapchainImageIndex],
		VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_TRANSFER_BIT,
		VK_ACCESS_2_TRANSFER_WRITE_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

	VkRenderingAttachmentInfo colorAttachment = vkinit::attachmentInfo(swapchainImageViews[swapchainImageIndex], nullptr, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
	VkRenderingInfo renderInfo = vkinit::renderingInfo(swapchainExtent, &colorAttachment, nullptr);

	vkCmdBeginRendering(cmd, &renderInfo);

	ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), cmd);

	vkCmdEndRendering(cmd);
	gpuProfiler.end(cmd, slot, GpuPass::Ui);
}

// Finishes the command buffer, submits it and presents the swapchain image.
void VulkanEngine::submitAndPresent(VkCommandBuffer cmd, uint32_t swapchainImageIndex)
{
	// set swapchain image layout to Present so we can show it
	vkutil::transitionImage(
		cmd,
		swapchainImages[swapchainImageIndex],
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_PIPELINE_STAGE_2_NONE,
		VK_ACCESS_2_NONE);
	swapchainImageInitialized[swapchainImageIndex] = true;

	//finalize the command buffer (we can no longer add commands, but it can now be executed)
	VK_CHECK(vkEndCommandBuffer(cmd));

	//the submit waits on the swapchain acquire semaphore and signals the per-image render semaphore plus the frame timeline

	VkCommandBufferSubmitInfo cmdinfo = vkinit::commandBufferSubmitInfo(cmd);

	timelineValue++;
	getCurrentFrame().frameTimelineValue = timelineValue;

	VkSemaphoreSubmitInfo waitInfo = vkinit::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, getCurrentFrame().swapchainSemaphore);

	VkSemaphoreSubmitInfo signalInfos[2];
	signalInfos[0] = vkinit::semaphoreSubmitInfo(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, swapchainRenderSemaphores[swapchainImageIndex]);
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

void VulkanEngine::draw()
{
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

	recordBackgroundPass(cmd);
	recordGeometryPass(cmd);
	recordTonemapPass(cmd);
	recordBlitPass(cmd, swapchainImageIndex);
	recordUiPass(cmd, swapchainImageIndex);

	submitAndPresent(cmd, swapchainImageIndex);
}

// Rebuilds the GPU scene table and records its upload into `cmd`. Frames in flight keep the old buffers, so nothing
// waits; each slot rebinds on its own turn (syncGpuSceneSlot). Runs only when the scene structure changes.
void VulkanEngine::rebuildGpuScene(VkCommandBuffer cmd)
{
    gpuScene.rebuild(loadedScenes, cmd);
    gpuProfiler.discardCullSamples();
    gpuSceneVersion = sceneStructureVersion;
}

void VulkanEngine::syncGpuSceneSlot(uint32_t slot)
{
    if (slotSceneVersion[slot] == gpuSceneVersion) return;
    gpuCuller.resizeSlot(slot, gpuScene);
    vkutil::writeBuffer(device, frames[slot].globalDescriptor, GLOBAL_BINDING_OBJECTS,
        VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, gpuScene.objectBuffer());
    slotSceneVersion[slot] = gpuSceneVersion;
}

void VulkanEngine::markTransformsDirty(const Node& node)
{
    // A stale table is rebuilt (and fully uploaded) before the next frame records.
    if (gpuSceneVersion != sceneStructureVersion) return;
    gpuScene.markTransformsDirty(node);
}

// Replaces the scene registered under key. The next updateScene rebuilds the GPU table.
void VulkanEngine::setScene(const std::string& key, std::shared_ptr<LoadedScene> scene)
{
    loadedScenes[key] = std::move(scene);
    sceneStructureVersion++;
}

// The culling dispatch must be recorded outside the rendering instance begun afterwards. Returns the CPU time spent:
// CPU geometry recording time is the visibility work plus the draw loop in every mode, so the modes compare fairly.
// The GPU path does its transparent sort in prepare() before the render pass begins.
std::chrono::steady_clock::duration VulkanEngine::recordGpuCulling(VkCommandBuffer cmd)
{
    const auto prepareStart = std::chrono::steady_clock::now();
    const uint32_t slot = getCurrentFrameSlot();

    // Publishes the counters of this slot's previous GPU-culled frame, so these stats describe that earlier frame.
    if (const auto previous = gpuCuller.collect(slot)) {
        stats.candidateSurfaces = previous->candidates;
        stats.culledSurfaces = previous->candidates - previous->visibleSurfaces;
        stats.drawcallCount = static_cast<int>(previous->visibleSurfaces);
        stats.triangleCount = static_cast<int>(previous->visibleTriangles);
    }

    gpuCuller.prepare(slot, gpuScene, glm::vec3(glm::inverse(sceneData.view)[3]));
    if (!gpuScene.empty()) {
        gpuCuller.record(cmd, slot, gpuScene, gpuProfiler);
    } else {
        stats.candidateSurfaces = 0;
        stats.culledSurfaces = 0;
        stats.drawcallCount = 0;
        stats.triangleCount = 0;
    }
    return std::chrono::steady_clock::now() - prepareStart;
}

namespace {

// Dynamic state: opaque pass - back-face cull, depth test+write on
void setOpaqueState(VkCommandBuffer cmd) {
    vkCmdSetCullMode(cmd, VK_CULL_MODE_BACK_BIT);
    vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetDepthTestEnable(cmd, VK_TRUE);
    vkCmdSetDepthWriteEnable(cmd, VK_TRUE);
    vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);
}

// Dynamic state: transparent pass - no cull, depth test on but writes off
void setTransparentState(VkCommandBuffer cmd) {
    vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
    vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
    vkCmdSetDepthTestEnable(cmd, VK_TRUE);
    vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
    vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);
}

// Records the mesh passes in order: opaque state + opaque draws, editor guides, transparent state + transparent draws.
// Viewport and scissor are dynamic state set once here; the guide pipeline sets the same values itself, so they hold
// across it. Both callables receive the binder; guides replace the mesh bindings, so it is invalidated after them.
template <class DrawOpaque, class DrawTransparent>
void recordMeshPasses(VkCommandBuffer cmd, VkDescriptorSet globalDescriptor, const EditorGuides& guides,
    const glm::mat4& viewProjection, VkExtent2D extent, DrawOpaque&& drawOpaque, DrawTransparent&& drawTransparent)
{
    const VkViewport viewport{ 0.f, 0.f, static_cast<float>(extent.width), static_cast<float>(extent.height), 0.f, 1.f };
    const VkRect2D scissor{ { 0, 0 }, extent };
    vkCmdSetViewport(cmd, 0, 1, &viewport);
    vkCmdSetScissor(cmd, 0, 1, &scissor);

    SurfaceBinder binder{ cmd, globalDescriptor };

    setOpaqueState(cmd);
    drawOpaque(binder);

    // Guides use the opaque depth buffer, but do not occlude transparent models.
    guides.draw(cmd, globalDescriptor, viewProjection, extent);
    binder.invalidatePipeline();

    setTransparentState(cmd);
    drawTransparent(binder);
}


GPULight toGpuLight(const SceneLight& light, float unitsPerMeter, const LightingSettings& settings)
{
    // Intensity is defined per meter^2; shader distances are world units.
    const bool directional = light.type == LightType::Directional;
    const float radiusScale = directional ? 1.f : unitsPerMeter * unitsPerMeter;
    const float importedScale = light.emissive ? settings.emissiveScale
        : directional ? settings.directionalScale : settings.punctualScale;
    GPULight out {};
    out.color = light.color * light.intensity * importedScale * radiusScale;
    out.position = light.position;
    out.direction = glm::normalize(light.direction);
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

} // namespace

void VulkanEngine::gatherLights()
{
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
            uploadedLights.lights.push_back(toGpuLight(light, scene->unitsPerMeter, lighting));
        }
    }
    stats.enabledLights = enabled;
    sceneData.lightCount = static_cast<uint32_t>(uploadedLights.lights.size());
}

void VulkanEngine::writeSceneData()
{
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
}

void VulkanEngine::initShadowResources()
{
    static_assert(SHADOW_CASCADE_COUNT == learning::kShadowCascadeCount);
    for (int i = 0; i < SHADOW_CASCADE_COUNT; i++) {
        shadowMaps[i] = vkutil::createImage(device, allocator, VkExtent3D{ SHADOW_MAP_SIZE, SHADOW_MAP_SIZE, 1 },
            VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false);
        // Read with nearest sampling and compared manually in basic.slang.
        sceneData.shadowTexIDs[i] = addGlobalTexture(shadowMaps[i].imageView, defaultSamplerNearest);
    }

    VkShaderModule vertexShader;
    VkShaderModule fragmentShader;
    if (!vkutil::loadShaderModule("shadow.vert", device, &vertexShader)
        || !vkutil::loadShaderModule("shadow.frag", device, &fragmentShader)) {
        fmt::println("Error when building the shadow shader modules");
        abort();
    }

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUShadowPushConstants);
    VkPipelineLayoutCreateInfo layoutInfo = vkinit::pipelineLayoutCreateInfo();
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &gpuSceneDataDescriptorLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &shadowPipelineLayout));

    PipelineBuilder builder;
    builder.setShaders(vertexShader, fragmentShader);
    builder.setInputTopology(VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    builder.setPolygonMode(VK_POLYGON_MODE_FILL);
    builder.setMultisamplingNone();
    builder.disableBlending();
    builder.setDepthOnly();
    builder.setDepthFormat(shadowMaps[0].imageFormat);
    builder.pipelineLayout = shadowPipelineLayout;
    shadowPipeline = builder.buildPipeline(device);
    if (shadowPipeline == VK_NULL_HANDLE) abort();

    vkDestroyShaderModule(device, fragmentShader, nullptr);
    vkDestroyShaderModule(device, vertexShader, nullptr);
}

// Fits the sun's cascades to the camera and publishes them (and this frame's on/off state) in the scene uniforms.
void VulkanEngine::updateShadowCascades()
{
    // The shadow caster is the editor sun when it is on, else the first enabled directional light.
    glm::vec3 lightDirection(sceneData.sunlightDirection);
    int casterIndex = -1; // index in the uploaded light list; -1 is the editor sun
    bool haveCaster = lighting.sunEnabled;
    if (!lighting.sunEnabled && uploadedLights.firstDirectional >= 0) {
        haveCaster = true;
        casterIndex = uploadedLights.firstDirectional;
        lightDirection = uploadedLights.lights[casterIndex].direction;
    }
    sceneData.shadowLightIndex = casterIndex;
    shadowPassActive = shadows.enabled && haveCaster && !gpuScene.empty() && glm::dot(lightDirection, lightDirection) > 1e-8f
        && shadows.distance > 1.f && drawExtent.width > 0 && drawExtent.height > 0;
    sceneData.shadowEnabled = shadowPassActive ? 1 : 0;
    if (!shadowPassActive) return;

    // Bounding sphere of everything that can cast a shadow.
    glm::vec3 lowest(std::numeric_limits<float>::max());
    glm::vec3 highest(std::numeric_limits<float>::lowest());
    for (const GpuSceneObject& object : gpuScene.objects()) {
        lowest = glm::min(lowest, object.worldBounds.center - object.worldBounds.halfExtents);
        highest = glm::max(highest, object.worldBounds.center + object.worldBounds.halfExtents);
    }

    learning::ShadowCascadeInput input{};
    input.view = sceneData.view;
    input.fovY = glm::radians(cameraFovYDegrees);
    input.aspect = static_cast<float>(drawExtent.width) / static_cast<float>(drawExtent.height);
    input.nearPlane = std::max(cameraNearPlane, shadows.distance / shadowNearDivisor);
    input.shadowDistance = shadows.distance;
    input.lightDirection = lightDirection;
    input.sceneCenter = (lowest + highest) * 0.5f;
    input.sceneRadius = glm::length(highest - lowest) * 0.5f;
    input.mapSize = SHADOW_MAP_SIZE;
    const learning::ShadowCascadeSet cascades = learning::computeShadowCascades(input);

    glm::vec4 splits(0.f), texelSizes(0.f), depthBiases(0.f);
    for (int i = 0; i < SHADOW_CASCADE_COUNT; i++) {
        shadowViewProj[i] = cascades.viewProj[i];
        sceneData.cascadeViewProj[i] = cascades.viewProj[i];
        splits[i] = cascades.splitFar[i];
        texelSizes[i] = cascades.texelWorldSize[i];
        // Bias is authored in texels along the light; the shader compares in [0,1] depth.
        depthBiases[i] = shadows.depthBiasTexels * cascades.texelWorldSize[i] / cascades.depthRange[i];
    }
    sceneData.cascadeSplits = splits;
    sceneData.cascadeTexelSize = texelSizes;
    sceneData.cascadeDepthBias = depthBiases;
    sceneData.shadowNormalBiasTexels = shadows.normalBiasTexels;
}

// Renders the sun's depth cascades. Always transitions the maps (cleared, empty when shadows are off) so the
// descriptors never see an undefined layout.
void VulkanEngine::recordShadowPass(VkCommandBuffer cmd)
{
    const VkExtent2D extent{ SHADOW_MAP_SIZE, SHADOW_MAP_SIZE };
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(sceneData.view)[3]);
    const auto& objects = gpuScene.objects();

    for (int cascade = 0; cascade < SHADOW_CASCADE_COUNT; cascade++) {
        AllocatedImage& map = shadowMaps[cascade];
        vkutil::transitionImage(cmd, map.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);

        VkRenderingAttachmentInfo depthAttachment = vkinit::depthAttachmentInfo(map.imageView, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL);
        VkRenderingInfo renderInfo{ .sType = VK_STRUCTURE_TYPE_RENDERING_INFO };
        renderInfo.renderArea = VkRect2D{ { 0, 0 }, extent };
        renderInfo.layerCount = 1;
        renderInfo.pDepthAttachment = &depthAttachment;
        vkCmdBeginRendering(cmd, &renderInfo);

        if (shadowPassActive) {
            const VkViewport viewport{ 0.f, 0.f, static_cast<float>(SHADOW_MAP_SIZE), static_cast<float>(SHADOW_MAP_SIZE), 0.f, 1.f };
            const VkRect2D scissor{ { 0, 0 }, extent };
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            // No culling: open, single-sided geometry must still block light.
            vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
            vkCmdSetFrontFace(cmd, VK_FRONT_FACE_COUNTER_CLOCKWISE);
            vkCmdSetDepthTestEnable(cmd, VK_TRUE);
            vkCmdSetDepthWriteEnable(cmd, VK_TRUE);
            vkCmdSetDepthCompareOp(cmd, VK_COMPARE_OP_GREATER_OR_EQUAL);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipeline);
            const VkDescriptorSet globalDescriptor = getCurrentFrame().globalDescriptor;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, shadowPipelineLayout, 0, 1, &globalDescriptor, 0, nullptr);
            vkCmdPushConstants(cmd, shadowPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(GPUShadowPushConstants),
                &shadowViewProj[cascade]);

            // Opaque casters only; the caster volume is the cascade's box, culled on the CPU in every cull mode.
            const auto casterIds = cpuDrawList.prepareFrustumCulled(gpuScene, cameraPos,
                learning::extractFrustumPlanes(shadowViewProj[cascade]));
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
        vkutil::transitionImage(cmd, map.image, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
    }
}

// CPU path: one direct indexed draw per visible surface. firstInstance is the object id.
void VulkanEngine::drawGeometry(VkCommandBuffer cmd)
{
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(sceneData.view)[3]);
    const auto& objects = gpuScene.objects();
    const auto opaqueIds = cullMode == CullMode::Cpu
        ? cpuDrawList.prepareFrustumCulled(gpuScene, cameraPos, learning::extractFrustumPlanes(sceneData.viewproj))
        : cpuDrawList.prepareUnculled(gpuScene, cameraPos);
    const auto transparentIds = cpuDrawList.transparentIds();
    stats.candidateSurfaces = static_cast<uint32_t>(objects.size());
    stats.culledSurfaces = stats.candidateSurfaces - static_cast<uint32_t>(
        opaqueIds.size() + transparentIds.size());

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

    recordMeshPasses(cmd, getCurrentFrame().globalDescriptor, editorGuides, sceneData.viewproj, drawExtent,
        [&](SurfaceBinder& binder) {
            for (uint32_t objectId : opaqueIds) draw(binder, objectId);
        },
        [&](SurfaceBinder& binder) {
            for (uint32_t objectId : transparentIds) draw(binder, objectId);
        });
    stats.apiDrawCalls = drawCalls;
}

// GPU path. The compute pass (recorded before vkCmdBeginRendering) already wrote the compacted opaque records, run
// counters and an instanceCount 0/1 command per transparent object; see GpuCuller. Stats come from the shader's
// counters instead of being counted here (recordGpuCulling).
void VulkanEngine::drawGeometryGpuCulled(VkCommandBuffer cmd)
{
    const uint32_t slot = getCurrentFrameSlot();
    uint32_t apiDrawCalls = 0;
    recordMeshPasses(cmd, getCurrentFrame().globalDescriptor, editorGuides, sceneData.viewproj, drawExtent,
        [&](SurfaceBinder& binder) { apiDrawCalls += gpuCuller.drawOpaque(cmd, slot, gpuScene, binder); },
        [&](SurfaceBinder& binder) { apiDrawCalls += gpuCuller.drawTransparent(cmd, slot, binder); });
    stats.apiDrawCalls = apiDrawCalls;
}

void VulkanEngine::run(Camera& camera)
{
	auto start = std::chrono::steady_clock::now();
    if (resizeRequested && !resizeSwapchain()) {
        return;
    }
    // UI gizmos need this frame's projection, including immediately after resize.
    drawExtent.height = static_cast<uint32_t>(std::min(swapchainExtent.height, drawImage.imageExtent.height) * renderScale);
    drawExtent.width = static_cast<uint32_t>(std::min(swapchainExtent.width, drawImage.imageExtent.width) * renderScale);
    if (drawExtent.width == 0 || drawExtent.height == 0) return;
    sceneData.proj = glm::perspective(glm::radians(cameraFovYDegrees),
        static_cast<float>(drawExtent.width) / static_cast<float>(drawExtent.height), cameraFarPlane, cameraNearPlane);
    sceneData.proj[1][1] *= -1;
	assetStreamer.update();
	handleImGui(camera);

	updateScene(camera.getViewMatrix());

	draw();

	auto end = std::chrono::steady_clock::now();
	auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(end - start);

	stats.frametime = elapsed.count() / 1000.f;
}

void VulkanEngine::updateScene(const glm::mat4& viewMatrix)
{
	sceneData.view = viewMatrix;
	sceneData.viewproj = sceneData.proj * viewMatrix;
	const auto frustumPlanes = learning::extractFrustumPlanes(sceneData.viewproj);
	for (size_t i = 0; i < frustumPlanes.size(); i++) {
		sceneData.frustumPlanes[i] = glm::vec4(frustumPlanes[i].inwardNormal, frustumPlanes[i].offset);
	}
    gatherLights();
    updateShadowCascades();

}

FrameData& VulkanEngine::getCurrentFrame()
{
    return frames[frameNumber % FRAME_OVERLAP];
}

void VulkanEngine::initVulkan()
{
    vkb::InstanceBuilder builder;

    // make the vulkan instance, with basic debug features
    auto inst_ret = builder.set_app_name("Example Vulkan Application")
                        .request_validation_layers(bUseValidationLayers)
                        .use_default_debug_messenger()
                        .require_api_version(1, 3, 0)
                        .enable_extension(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME)
                        .enable_extension(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    
    // Enable enhanced validation features when validation layers are active
    // Best practices validation warns about non-optimal Vulkan usage patterns
    // Synchronization validation catches synchronization errors and over-broad barriers
    if (bUseValidationLayers) {
        inst_ret.add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_BEST_PRACTICES_EXT)
                .add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
        // VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT is optional but expensive
    }
    
    auto instance_result = inst_ret.build();

    vkb::Instance vkb_inst = instance_result.value();

    // grab the instance
    instance = vkb_inst.instance;
    debug_messenger = vkb_inst.debug_messenger;

    SDL_Vulkan_CreateSurface(window, instance, &surface);

    VkPhysicalDeviceVulkan13Features features13 {};
	features13.dynamicRendering = true;
	features13.synchronization2 = true;
	features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;

   VkPhysicalDeviceVulkan12Features features12 {};
   features12.bufferDeviceAddress = true;
   features12.descriptorIndexing = true;
   features12.descriptorBindingPartiallyBound = true;
   features12.descriptorBindingSampledImageUpdateAfterBind = true;
   features12.runtimeDescriptorArray = true;
   features12.timelineSemaphore = true;
   features12.drawIndirectCount = true;
   features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;

   VkPhysicalDeviceVulkan11Features features11 {};
   features11.shaderDrawParameters = true;
   features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;

    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenanceFeatures{};
    maintenanceFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT;
    maintenanceFeatures.swapchainMaintenance1 = VK_TRUE;

    // use vkbootstrap to select a gpu.
    // We want a gpu that can write to the SDL surface and supports vulkan 1.2
    vkb::PhysicalDeviceSelector selector { vkb_inst };
    VkPhysicalDeviceFeatures requiredFeatures {};
    // Indirect draws carry the object slot in firstInstance.
    requiredFeatures.drawIndirectFirstInstance = VK_TRUE;
    // One vkCmdDrawIndexedIndirect submits a run of records.
    requiredFeatures.multiDrawIndirect = VK_TRUE;
    vkb::PhysicalDevice physicalDevice = selector.set_minimum_version(1, 3)
        .set_required_features(requiredFeatures)
        .set_required_features_13(features13)
        .set_required_features_12(features12)
        .set_required_features_11(features11)
        .set_surface(surface)
        .add_required_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)
        .add_required_extension(VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME)
        .add_required_extension_features(maintenanceFeatures)
        .select()
        .value();


    VkPhysicalDeviceFeatures features {};
    features.samplerAnisotropy = VK_TRUE;
    bool anisotropySupported = physicalDevice.enable_features_if_present(features);
    maxSamplerAnisotropy = anisotropySupported ? std::min(16.f, physicalDevice.properties.limits.maxSamplerAnisotropy) : 0.f;

    // create the final vulkan device

    vkb::DeviceBuilder deviceBuilder { physicalDevice };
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

void VulkanEngine::initSwapchain()
{
    while (!createSwapchain()) {
        SDL_Event event;
        if (SDL_WaitEventTimeout(&event, 100) && event.type == SDL_QUIT)
            throw std::runtime_error("Window closed before swapchain initialization");
    }
    createRenderTargets(swapchainExtent);
}

void VulkanEngine::createRenderTargets(VkExtent2D extent)
{
	VkExtent3D size = { extent.width, extent.height, 1 };

	drawImage = vkutil::createImage(device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT,
		VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, false);

	depthImage = vkutil::createImage(device, allocator, size, VK_FORMAT_D32_SFLOAT,
		VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, false);

	postProcessingImage = vkutil::createImage(device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT,
		VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, false);
	createBloomTargets(extent);
}

void VulkanEngine::createBloomTargets(VkExtent2D extent)
{
	destroyBloomTargets();
	const uint32_t width = std::max(1u, extent.width / 2);
	const uint32_t height = std::max(1u, extent.height / 2);
	bloomMipCount = std::min<uint32_t>(kBloomMaxMips, 1 + static_cast<uint32_t>(std::floor(std::log2(static_cast<float>(std::min(width, height))))));
	bloomImage = vkutil::createImageWithMips(device, allocator, VkExtent3D{ width, height, 1 }, VK_FORMAT_R16G16B16A16_SFLOAT,
		VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, bloomMipCount);
	for (uint32_t mip = 0; mip < bloomMipCount; mip++) {
		VkImageViewCreateInfo viewInfo = vkinit::imageViewCreateInfo(VK_FORMAT_R16G16B16A16_SFLOAT, bloomImage.image, VK_IMAGE_ASPECT_COLOR_BIT);
		viewInfo.subresourceRange.baseMipLevel = mip;
		VK_CHECK(vkCreateImageView(device, &viewInfo, nullptr, &bloomViews[mip]));
	}
}

void VulkanEngine::destroyBloomTargets()
{
	for (VkImageView& view : bloomViews) {
		if (view != VK_NULL_HANDLE) {
			vkutil::deferDestroyImage(VK_NULL_HANDLE, view, VK_NULL_HANDLE);
			view = VK_NULL_HANDLE;
		}
	}
	bloomImage = {};
	bloomMipCount = 0;
}

void VulkanEngine::writeDrawImageDescriptor()
{
	if (drawImageDescriptors == VK_NULL_HANDLE) {
		return;
	}

	VkDescriptorImageInfo imgInfo{};
	imgInfo.imageView = drawImage.imageView;
	imgInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

	VkWriteDescriptorSet write{};
	write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	write.dstSet = drawImageDescriptors;
	write.dstBinding = 0;
	write.descriptorCount = 1;
	write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	write.pImageInfo = &imgInfo;

	vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}


bool VulkanEngine::createSwapchain()
{
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
        return false;
    int width = 0, height = 0;
    SDL_Vulkan_GetDrawableSize(window, &width, &height);
    if (width <= 0 || height <= 0)
        return false;

	vkb::SwapchainBuilder swapchainBuilder{ chosenGPU,device,surface };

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
		.set_desired_format(VkSurfaceFormatKHR{ .format = swapchainImageFormat, .colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR })
		.set_desired_present_mode(presentMode)
		.set_desired_extent(width, height)
		.add_image_usage_flags(VK_IMAGE_USAGE_TRANSFER_DST_BIT)
		.add_pNext(&modesInfo)
        .build();
    if (!swapchainResult) {
        if (swapchainResult.vk_result() == VK_ERROR_OUT_OF_DATE_KHR)
            return false;
        throw std::runtime_error("Failed to create swapchain: " + swapchainResult.error().message());
    }
    vkb::Swapchain vkbSwapchain = swapchainResult.value();

	swapchainExtent = vkbSwapchain.extent;
    windowExtent = swapchainExtent;
	//store swapchain and its related images
	swapchain = vkbSwapchain.swapchain;
	swapchainImages = vkbSwapchain.get_images().value();
	swapchainImageViews = vkbSwapchain.get_image_views().value();
	swapchainImageInitialized.assign(swapchainImages.size(), false);

	VkSemaphoreCreateInfo semaphoreCreateInfo = vkinit::semaphoreCreateInfo();
	swapchainRenderSemaphores.resize(swapchainImages.size());
	swapchainPresentFences.resize(swapchainImages.size());
	swapchainPresentPending.assign(swapchainImages.size(), false);
	VkFenceCreateInfo fenceCreateInfo{ .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
	for (size_t i = 0; i < swapchainRenderSemaphores.size(); i++) {
		VK_CHECK(vkCreateSemaphore(device, &semaphoreCreateInfo, nullptr, &swapchainRenderSemaphores[i]));
		VK_CHECK(vkCreateFence(device, &fenceCreateInfo, nullptr, &swapchainPresentFences[i]));
	}
    return true;
}
void VulkanEngine::destroySwapchain()
{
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

bool VulkanEngine::resizeSwapchain()
{
    resizeRequested = true;
    if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED)
        return false;

    int width = 0, height = 0;
    SDL_Vulkan_GetDrawableSize(window, &width, &height);
    if (width <= 0 || height <= 0)
        return false;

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
    if (capabilities.currentExtent.width == 0 || capabilities.currentExtent.height == 0
        || capabilities.maxImageExtent.width == 0 || capabilities.maxImageExtent.height == 0)
        return false;

    destroySwapchain();
    // The surface can change again inside the builder. A deferred creation leaves
    // a null swapchain and the resize request pending; run() must skip this frame.
    if (!createSwapchain())
        return false;

    createRenderTargets(swapchainExtent);
    writeDrawImageDescriptor();
    resizeRequested = false;
    return true;
}

void VulkanEngine::initCommands()
{
    // create a command pool for commands submitted to the graphics queue.
    // we also want the pool to allow for resetting of individual command buffers
    VkCommandPoolCreateInfo commandPoolInfo = vkinit::commandPoolCreateInfo(graphicsQueueFamily, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT);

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

void VulkanEngine::initSyncStructures()
{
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


void VulkanEngine::initImGui()
{
    // 1: create descriptor pool for IMGUI
    //  the size of the pool is very oversize, but it's copied from imgui demo
    //  itself.
    VkDescriptorPoolSize pool_sizes[] = { { VK_DESCRIPTOR_TYPE_SAMPLER, 1000 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1000 },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1000 },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1000 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 1000 },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 1000 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1000 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1000 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1000 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1000 },
        { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 1000 } };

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

	//dynamic rendering parameters for imgui to use
	init_info.PipelineRenderingCreateInfo = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
	init_info.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
	init_info.PipelineRenderingCreateInfo.pColorAttachmentFormats = &swapchainImageFormat;

	init_info.MSAASamples = VK_SAMPLE_COUNT_1_BIT;

	ImGui_ImplVulkan_Init(&init_info);

}

void VulkanEngine::initPipelines()
{
    // COMPUTE PIPELINES
    initBackgroundPipelines();
    initPostProcessPipeline();
    initBloomPipeline();

    meshPipelines.buildPipelines(this);
    editorGuides.init(device, gpuSceneDataDescriptorLayout, drawImage.imageFormat, depthImage.imageFormat);
    initShadowResources();
}

void VulkanEngine::initDescriptors()
{
    // Descriptor pool for every set below. Sets and their descriptors:
    //   draw image:                    1 set  x (1 storage image)
    //   global, per frame slot:        2 sets x (1 uniform buffer, MAX_GLOBAL_TEXTURES samplers, 2 storage buffers)
    //   cull (GpuCuller), per slot:    2 sets x (8 storage buffers, 1 uniform buffer)
    // = 5 sets, 4 uniform buffers, 20 storage buffers, 2 * MAX_GLOBAL_TEXTURES samplers, 1 storage image.
    // Ratios are descriptors per maxSets, rounded up from those totals (10 sets leave headroom).
    constexpr uint32_t maxSets = 10;
    std::vector<DescriptorAllocator::PoolSizeRatio> sizes = {
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, float(FRAME_OVERLAP * MAX_GLOBAL_TEXTURES) / maxSets },
    };

    globalDescriptorAllocator.initPool(device, maxSets, sizes);

    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        drawImageDescriptorLayout = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT);
    }
    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        builder.addBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_GLOBAL_TEXTURES); // Global texture array
        builder.addBinding(GLOBAL_BINDING_OBJECTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER); // Per-surface object data
        builder.addBinding(GLOBAL_BINDING_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER); // Scene lights

        // textures can be added while the other frame is still in flight
        VkDescriptorBindingFlags bindFlags[4] = { 0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0, 0 };
        VkDescriptorSetLayoutBindingFlagsCreateInfo extendedInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        extendedInfo.bindingCount = 4;
        extendedInfo.pBindingFlags = bindFlags;
        
        gpuSceneDataDescriptorLayout = builder.build(device, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, &extendedInfo, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT);
    }


    drawImageDescriptors = globalDescriptorAllocator.allocate(device, drawImageDescriptorLayout);
    writeDrawImageDescriptor();

    std::array<VkBuffer, FRAME_OVERLAP> sceneUniforms;
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        frames[i].globalDescriptor = globalDescriptorAllocator.allocate(device, gpuSceneDataDescriptorLayout);
        frames[i].sceneDataBuffer = vkutil::createBuffer(allocator, sizeof(GPUSceneData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        vkutil::writeBuffer(device, frames[i].globalDescriptor, 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, frames[i].sceneDataBuffer.buffer, sizeof(GPUSceneData));
        sceneUniforms[i] = frames[i].sceneDataBuffer.buffer;
        frames[i].lightBuffer = vkutil::createBuffer(allocator, sizeof(GPULight) * MAX_SCENE_LIGHTS, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        vkutil::writeBuffer(device, frames[i].globalDescriptor, GLOBAL_BINDING_LIGHTS, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, frames[i].lightBuffer.buffer);
    }

    // The cull descriptor sets come from the pool above, so the culler is created after it. The scene is built (and the
    // culler's buffers and descriptors written) by the first updateScene.
    gpuScene.init(allocator);
    gpuCuller.init(device, allocator, globalDescriptorAllocator, sceneUniforms);
}

void MeshPipelines::buildPipelines(VulkanEngine* engine)
{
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


	VkDescriptorSetLayout layouts[] = { engine->gpuSceneDataDescriptorLayout };

	VkPipelineLayoutCreateInfo mesh_layout_info = vkinit::pipelineLayoutCreateInfo();
	mesh_layout_info.setLayoutCount = 1;
	mesh_layout_info.pSetLayouts = layouts;

	VkPipelineLayout newLayout;
	VK_CHECK(vkCreatePipelineLayout(engine->device, &mesh_layout_info, nullptr, &newLayout));

    opaquePipeline.layout = newLayout;
    transparentPipeline.layout = newLayout;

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

	//render format
	pipelineBuilder.setColorAttachmentFormat(engine->drawImage.imageFormat);
	pipelineBuilder.setDepthFormat(engine->depthImage.imageFormat);

	// use the triangle layout we created
	pipelineBuilder.pipelineLayout = newLayout;

	// finally build the pipeline
    opaquePipeline.pipeline = pipelineBuilder.buildPipeline(engine->device);

	// create the transparent variant (only blending differs; depth/cull are dynamic)
	pipelineBuilder.enableBlendingAdditive();

	transparentPipeline.pipeline = pipelineBuilder.buildPipeline(engine->device);

	vkDestroyShaderModule(engine->device, meshFragShader, nullptr);
	vkDestroyShaderModule(engine->device, meshVertexShader, nullptr);
}

void VulkanEngine::initPostProcessPipeline() {
	VkDescriptorSetLayoutBinding drawBind{};
	drawBind.binding = 0;
	drawBind.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
	drawBind.descriptorCount = 1;
	drawBind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	VkDescriptorSetLayoutBinding postBind{};
	postBind.binding = 1;
	postBind.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	postBind.descriptorCount = 1;
	postBind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	VkDescriptorSetLayoutBinding bloomBind{};
	bloomBind.binding = 2;
	bloomBind.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bloomBind.descriptorCount = 1;
	bloomBind.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	VkDescriptorSetLayoutBinding bindings[] = { drawBind, postBind, bloomBind };

	VkDescriptorSetLayoutCreateInfo layoutInfo{};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; 
	layoutInfo.bindingCount = 3;
	layoutInfo.pBindings = bindings;

	VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &postProcessImageLayout));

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

void VulkanEngine::initBloomPipeline()
{
	VkSamplerCreateInfo samplerInfo{ .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	VK_CHECK(vkCreateSampler(device, &samplerInfo, nullptr, &bloomSampler));

	VkDescriptorSetLayoutBinding bindings[2]{};
	bindings[0].binding = 0;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[0].descriptorCount = 1;
	bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	bindings[1].binding = 1;
	bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	bindings[1].descriptorCount = 1;
	bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

	VkDescriptorSetLayoutCreateInfo layoutInfo{ .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
	layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
	layoutInfo.bindingCount = 2;
	layoutInfo.pBindings = bindings;
	VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &bloomDescriptorLayout));

	VkPushConstantRange pushRange{};
	pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	pushRange.offset = 0;
	pushRange.size = sizeof(GPUBloomPushConstants);
	VkPipelineLayoutCreateInfo pipelineLayoutInfo = vkinit::pipelineLayoutCreateInfo();
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &bloomDescriptorLayout;
	pipelineLayoutInfo.pushConstantRangeCount = 1;
	pipelineLayoutInfo.pPushConstantRanges = &pushRange;
	VK_CHECK(vkCreatePipelineLayout(device, &pipelineLayoutInfo, nullptr, &bloomPipelineLayout));

	bloomPipeline = vkutil::createComputePipeline(device, "bloom.comp", bloomPipelineLayout);
}

void VulkanEngine::handleImGui(Camera& camera) {
	// imgui new frame
	ImGui_ImplVulkan_NewFrame();
	ImGui_ImplSDL2_NewFrame();

	ImGui::NewFrame();

	Editor::handleUi(this, camera);


	ImGui::Render();
}

void MeshPipelines::clearResources(VkDevice device)
{
	if (opaquePipeline.pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(device, opaquePipeline.pipeline, nullptr);
		opaquePipeline.pipeline = VK_NULL_HANDLE;
	}
	if (transparentPipeline.pipeline != VK_NULL_HANDLE) {
		vkDestroyPipeline(device, transparentPipeline.pipeline, nullptr);
		transparentPipeline.pipeline = VK_NULL_HANDLE;
	}

	VkPipelineLayout layoutToDestroy = VK_NULL_HANDLE;
	if (opaquePipeline.layout != VK_NULL_HANDLE) {
		layoutToDestroy = opaquePipeline.layout;
	} else if (transparentPipeline.layout != VK_NULL_HANDLE) {
		layoutToDestroy = transparentPipeline.layout;
	}
	if (layoutToDestroy != VK_NULL_HANDLE) {
		vkDestroyPipelineLayout(device, layoutToDestroy, nullptr);
	}
	opaquePipeline.layout = VK_NULL_HANDLE;
	transparentPipeline.layout = VK_NULL_HANDLE;
}

void VulkanEngine::writeGlobalTexture(VkDescriptorSet set, int slot, VkImageView view, VkSampler sampler)
{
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

int VulkanEngine::addGlobalTexture(VkImageView view, VkSampler sampler)
{
    auto existing = globalTextureSlots.find({ view, sampler });
    if (existing != globalTextureSlots.end()) {
        return existing->second;
    }
    if (globalTextureCount >= MAX_GLOBAL_TEXTURES) {
        fmt::println("Global texture array is full ({} slots)", MAX_GLOBAL_TEXTURES);
        abort();
    }
    int index = globalTextureCount++;
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        writeGlobalTexture(frames[i].globalDescriptor, index, view, sampler);
    }
    globalTextureSlots[{ view, sampler }] = index;
    return index;
}

int VulkanEngine::reserveGlobalTexture(VkImageView placeholder, VkSampler sampler)
{
    if (globalTextureCount >= MAX_GLOBAL_TEXTURES) {
        fmt::println("Global texture array is full ({} slots)", MAX_GLOBAL_TEXTURES);
        abort();
    }
    int index = globalTextureCount++;
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        writeGlobalTexture(frames[i].globalDescriptor, index, placeholder, sampler);
    }
    return index;
}

void VulkanEngine::retargetGlobalTexture(int slot, VkImageView view, VkSampler sampler)
{
    // The current slot's previous submit has finished (beginFrame waited), so it can be rewritten now.
    const uint32_t current = getCurrentFrameSlot();
    writeGlobalTexture(frames[current].globalDescriptor, slot, view, sampler);
    // Other slots may still be in flight; they pick the write up when their frame begins.
    for (uint32_t s = 0; s < FRAME_OVERLAP; s++) {
        if (s != current) pendingTextureWrites[s].push_back({ slot, view, sampler });
    }
    globalTextureSlots[{ view, sampler }] = slot;
}

void VulkanEngine::applyPendingTextureWrites(uint32_t slot)
{
    for (const PendingTextureWrite& write : pendingTextureWrites[slot]) {
        writeGlobalTexture(frames[slot].globalDescriptor, write.slot, write.view, write.sampler);
    }
    pendingTextureWrites[slot].clear();
}

void VulkanEngine::forgetGlobalTexture(VkImageView view)
{
    // Leave descriptor slots untouched: submitted draws may still reference them.
    std::erase_if(globalTextureSlots, [view](const auto& entry) { return entry.first.first == view; });
    for (auto& pending : pendingTextureWrites) {
        std::erase_if(pending, [view](const PendingTextureWrite& write) { return write.view == view; });
    }
}

void VulkanEngine::forgetGlobalSampler(VkSampler sampler)
{
    std::erase_if(globalTextureSlots, [sampler](const auto& entry) { return entry.first.second == sampler; });
}
