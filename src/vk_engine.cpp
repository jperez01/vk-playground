#include "vk_engine.h"

#include "vk_images.h"
#include "vk_descriptors.h"
#include "upload_batch.h"
#include "runtime_paths.h"
#include "rendering_math.h"
#include "runtime_shader_files.h"
#include <algorithm>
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
    vkDeviceWaitIdle(device);

	meshPipelines.clearResources(device);
    editorGuides.cleanup(device);
	
	// Explicitly clear global resources so their RAII destructors fire before the device is destroyed
	drawImage = {};
	depthImage = {};
	postProcessingImage = {};
	whiteImage = {};
	blackImage = {};
	greyImage = {};
	errorCheckerboardImage = {};
    loadedScenes.clear();
    gpuObjects.clear();
    nodeObjectRanges.clear();
    objectBuffer = {};
    cullDataBuffer = {};
    opaqueWorkBuffer = {};

    for (auto& frame : frames) {
        frame.sceneDataBuffer = {};
        frame.objectStaging = {};
        frame.objectStagingCapacity = 0;
        frame.compactedBuffer = {};
        frame.runCountBuffer = {};
        frame.transparentWorkBuffer = {};
        frame.transparentCommandBuffer = {};
        frame.cullStatsBuffer = {};
        frame.cullStatsReadback = {};
        frame.cullStatsCandidates = 0;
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
	vkDestroyPipeline(device, cullPipeline, nullptr);
	vkDestroyPipelineLayout(device, cullPipelineLayout, nullptr);
	vkDestroyPipelineLayout(device, postProcessPipelineLayout, nullptr);

	vkDestroyDescriptorPool(device, globalDescriptorAllocator.pool, nullptr);
	vkDestroyDescriptorPool(device, imguiPool, nullptr);

	vkDestroyDescriptorSetLayout(device, drawImageDescriptorLayout, nullptr);
	vkDestroyDescriptorSetLayout(device, gpuSceneDataDescriptorLayout, nullptr);
	vkDestroyDescriptorSetLayout(device, postProcessImageLayout, nullptr);
	vkDestroyDescriptorSetLayout(device, cullDescriptorLayout, nullptr);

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
	const uint32_t slot = getCurrentFrameSlot();

	gpuProfiler.begin(cmd, slot, GpuPass::Geometry);

	// Transfers into the object buffer must be recorded outside the rendering instance begun below.
	flushDirtyObjects(cmd);

	// The culling dispatch must be recorded outside the rendering instance begun below.
	gpuCullSlotCount = 0;
	// CPU geometry recording time is the visibility work plus the draw loop, in every mode, so the modes compare
	// fairly. The GPU path does its sort/bounds/records in prepareGpuCulling before the render pass begins.
	std::chrono::steady_clock::duration prepareElapsed{};
	if (cullMode == CullMode::Gpu) {
		const auto prepareStart = std::chrono::steady_clock::now();
		collectGpuCullStats();
		gpuCullSlotCount = prepareGpuCulling();
		if (gpuCullSlotCount > 0) {
			recordGpuCullDispatch(cmd, opaqueCount, static_cast<uint32_t>(transparentDraws.size()));
		} else {
			stats.candidateSurfaces = 0;
			stats.culledSurfaces = 0;
			stats.drawcallCount = 0;
			stats.triangleCount = 0;
		}
		prepareElapsed = std::chrono::steady_clock::now() - prepareStart;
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

	// The culling modes are different workloads: restart the window when the mode changes.
	if (cullMode != geometryRecordMode) {
		geometryRecordMode = cullMode;
		geometryRecordWindow.reset();
	}
	geometryRecordWindow.push(totalMs.count());
	stats.geometryRecordTime = totalMs.count();
	stats.geometryRecordTimeAvg = geometryRecordWindow.mean();
	stats.geometryRecordTimeMax = geometryRecordWindow.max();
	stats.geometryRecordSamples = geometryRecordWindow.sampleCount();

	vkCmdEndRendering(cmd);
	gpuProfiler.end(cmd, slot, GpuPass::Geometry);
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

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipeline);

	VkDescriptorImageInfo drawInfo{ .sampler = VK_NULL_HANDLE, .imageView = drawImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
	VkDescriptorImageInfo postInfo{ .sampler = VK_NULL_HANDLE, .imageView = postProcessingImage.imageView, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };

	VkWriteDescriptorSet writes[2] = {};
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

	vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, postProcessPipelineLayout, 0, 2, writes);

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

	recordBackgroundPass(cmd);
	recordGeometryPass(cmd);
	recordTonemapPass(cmd);
	recordBlitPass(cmd, swapchainImageIndex);
	recordUiPass(cmd, swapchainImageIndex);

	submitAndPresent(cmd, swapchainImageIndex);
}

// Points `binding` of `set` at the whole of `buffer` as a storage buffer.
static void writeStorageBuffer(VkDevice device, VkDescriptorSet set, uint32_t binding, VkBuffer buffer)
{
    VkDescriptorBufferInfo info{ buffer, 0, VK_WHOLE_SIZE };
    VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    write.dstSet = set;
    write.dstBinding = binding;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    write.pBufferInfo = &info;
    vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

static GPUObjectData makeObjectData(const GpuSceneObject& o)
{
    return { o.world, glm::transpose(glm::inverse(o.world)), o.vertexAddress, o.materialAddress };
}

// Appends one object per surface of every MeshNode in the subtree; a node's surfaces stay contiguous.
static void appendNodeObjects(const Node& node, std::vector<GpuSceneObject>& objects,
    std::unordered_map<const Node*, NodeObjectRange>& ranges)
{
    if (const auto* meshNode = dynamic_cast<const MeshNode*>(&node); meshNode && meshNode->mesh) {
        const MeshAsset& mesh = *meshNode->mesh;
        const uint32_t first = static_cast<uint32_t>(objects.size());
        for (const GeoSurface& s : mesh.surfaces) {
            objects.push_back({
                .node = &node,
                .pipeline = s.material->data.pipeline,
                .indexBuffer = mesh.meshBuffers->indexBuffer.buffer,
                .indexCount = s.count,
                .firstIndex = s.startIndex,
                .transparent = s.material->data.passType == MaterialPass::Transparent,
                .bounds = s.bounds,
                .materialAddress = s.material->data.materialBuffer,
                .vertexAddress = mesh.meshBuffers->vertexBufferAddress,
                .world = node.worldTransform });
        }
        if (!mesh.surfaces.empty()) {
            ranges[&node] = { first, static_cast<uint32_t>(mesh.surfaces.size()) };
        }
    }
    for (const auto& child : node.children) {
        appendNodeObjects(*child, objects, ranges);
    }
}

// Rebuilds the object table and the device-local object buffer from the loaded scenes. Runs only when the scene
// structure changes. The wait-idle makes it safe to drop the old buffer and rewrite binding 2 of every slot.
void VulkanEngine::rebuildGpuScene()
{
    VK_CHECK(vkDeviceWaitIdle(device));

    gpuObjects.clear();
    nodeObjectRanges.clear();
    for (const auto& [name, scene] : loadedScenes) {
        for (const auto& top : scene->topNodes) {
            appendNodeObjects(*top, gpuObjects, nodeObjectRanges);
        }
    }
    objectDirtyFlags.assign(gpuObjects.size(), 0);
    dirtyObjects.clear();

    // Opaque work: every opaque object in (pipeline, index buffer) order, grouped into runs once per rebuild.
    opaqueDrawIndices.clear();
    transparentObjectIds.clear();
    for (uint32_t id = 0; id < gpuObjects.size(); id++) {
        (gpuObjects[id].transparent ? transparentObjectIds : opaqueDrawIndices).push_back(id);
    }
    sortOpaqueDrawIndices();
    opaqueCount = static_cast<uint32_t>(opaqueDrawIndices.size());
    const uint32_t transparentTotal = static_cast<uint32_t>(transparentObjectIds.size());

    opaqueRuns.clear();
    std::vector<GPUCullWorkItem> opaqueWork;
    opaqueWork.reserve(opaqueCount);
    for (uint32_t slot = 0; slot < opaqueCount; slot++) {
        const uint32_t id = opaqueDrawIndices[slot];
        const GpuSceneObject& o = gpuObjects[id];
        if (opaqueRuns.empty() || opaqueRuns.back().pipeline != o.pipeline || opaqueRuns.back().indexBuffer != o.indexBuffer) {
            opaqueRuns.push_back({ o.pipeline, o.indexBuffer, slot, 0, static_cast<uint32_t>(opaqueRuns.size()) });
        }
        opaqueRuns.back().length++;
        opaqueWork.push_back({ id, opaqueRuns.back().countIndex, opaqueRuns.back().start, 0 });
    }
    std::vector<GPUCullData> cullData;
    cullData.reserve(gpuObjects.size());
    for (const GpuSceneObject& o : gpuObjects) {
        cullData.push_back({ o.bounds.origin, o.indexCount, o.bounds.extents, o.firstIndex });
    }

    // Minimum of one element keeps every descriptor valid for the empty scene.
    constexpr VkBufferUsageFlags deviceStorage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    const size_t entries = std::max<size_t>(gpuObjects.size(), 1);
    objectBuffer = vkutil::createBuffer(allocator, sizeof(GPUObjectData) * entries, deviceStorage);
    cullDataBuffer = vkutil::createBuffer(allocator, sizeof(GPUCullData) * entries, deviceStorage);
    opaqueWorkBuffer = vkutil::createBuffer(allocator,
        sizeof(GPUCullWorkItem) * std::max<size_t>(opaqueCount, 1), deviceStorage);

    if (!gpuObjects.empty()) {
        std::vector<GPUObjectData> data;
        data.reserve(gpuObjects.size());
        for (const GpuSceneObject& o : gpuObjects) {
            data.push_back(makeObjectData(o));
        }
        UploadBatch batch(uploadContext);
        batch.uploadBuffer(objectBuffer.buffer, data.data(), sizeof(GPUObjectData) * data.size());
        batch.uploadBuffer(cullDataBuffer.buffer, cullData.data(), sizeof(GPUCullData) * cullData.size());
        if (opaqueCount > 0) {
            batch.uploadBuffer(opaqueWorkBuffer.buffer, opaqueWork.data(), sizeof(GPUCullWorkItem) * opaqueWork.size());
        }
        batch.submitAndWait();
    }

    // Nothing is in flight after the wait-idle, so every slot's buffers and descriptors can be replaced.
    // Cull descriptor bindings: 0 cullData, 1 objects, 2 cullStats, 3 compactedCommands, 4 runCounts,
    // 5 sceneData (2 and 5 are fixed in initDescriptors), 6 opaqueWork, 7 transparentWork, 8 transparentCommands.
    for (auto& frame : frames) {
        // Compacted records: at most one per opaque object. GPU-only.
        frame.compactedBuffer = vkutil::createBuffer(allocator,
            sizeof(VkDrawIndexedIndirectCommand) * std::max<uint32_t>(opaqueCount, 1),
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        // GPU-only: cleared with vkCmdFillBuffer and incremented by shader atomics, never touched by the host.
        frame.runCountBuffer = vkutil::createBuffer(allocator,
            sizeof(uint32_t) * std::max<size_t>(opaqueRuns.size(), 1),
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        frame.transparentWorkBuffer = vkutil::createBuffer(allocator,
            sizeof(uint32_t) * std::max<uint32_t>(transparentTotal, 1),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        frame.transparentCommandBuffer = vkutil::createBuffer(allocator,
            sizeof(VkDrawIndexedIndirectCommand) * std::max<uint32_t>(transparentTotal, 1),
            VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);

        writeStorageBuffer(device, frame.globalDescriptor, 2, objectBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 0, cullDataBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 1, objectBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 3, frame.compactedBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 4, frame.runCountBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 6, opaqueWorkBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 7, frame.transparentWorkBuffer.buffer);
        writeStorageBuffer(device, frame.cullDescriptor, 8, frame.transparentCommandBuffer.buffer);
    }
    gpuSceneVersion = sceneStructureVersion;
}

void VulkanEngine::markTransformsDirty(const Node& node)
{
    // A stale table is rebuilt (and fully uploaded) before the next frame records.
    if (gpuSceneVersion != sceneStructureVersion) return;
    if (const auto it = nodeObjectRanges.find(&node); it != nodeObjectRanges.end()) {
        for (uint32_t id = it->second.first; id < it->second.first + it->second.count; id++) {
            if (!objectDirtyFlags[id]) {
                objectDirtyFlags[id] = 1;
                dirtyObjects.push_back(id);
            }
        }
    }
    for (const auto& child : node.children) {
        markTransformsDirty(*child);
    }
}

// Refreshes dirty objects' cached world matrices and copies their GPUObjectData into the object buffer.
// Records outside vkCmdBeginRendering, before anything that reads the buffer in this submission.
void VulkanEngine::flushDirtyObjects(VkCommandBuffer cmd)
{
    if (dirtyObjects.empty()) return;
    std::sort(dirtyObjects.begin(), dirtyObjects.end());

    FrameData& frame = getCurrentFrame();
    const uint32_t count = static_cast<uint32_t>(dirtyObjects.size());
    if (count > frame.objectStagingCapacity) {
        uint32_t capacity = std::max<uint32_t>(frame.objectStagingCapacity, 256);
        while (capacity < count) capacity *= 2;
        // Safe to replace: beginFrame already waited for this slot's previous GPU use.
        frame.objectStaging = vkutil::createBuffer(allocator, sizeof(GPUObjectData) * capacity,
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
        frame.objectStagingCapacity = capacity;
    }

    auto* staged = static_cast<GPUObjectData*>(frame.objectStaging.allocation->GetMappedData());
    constexpr VkDeviceSize stride = sizeof(GPUObjectData);
    std::vector<VkBufferCopy> regions;
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t id = dirtyObjects[i];
        GpuSceneObject& object = gpuObjects[id];
        object.world = object.node->worldTransform;
        staged[i] = makeObjectData(object);
        // Staging is packed in id order, so adjacent ids make adjacent source ranges too.
        if (!regions.empty() && regions.back().dstOffset + regions.back().size == id * stride) {
            regions.back().size += stride;
        } else {
            regions.push_back({ i * stride, id * stride, stride });
        }
        objectDirtyFlags[id] = 0;
    }
    dirtyObjects.clear();
    VK_CHECK(vmaFlushAllocation(allocator, frame.objectStaging.allocation, 0, stride * count));

    constexpr VkPipelineStageFlags2 shaderStages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT
        | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    auto memoryBarrier = [cmd](VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                               VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };

    // Earlier submissions' shader reads of the object buffer must finish before the copy overwrites it.
    memoryBarrier(shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkCmdCopyBuffer(cmd, frame.objectStaging.buffer, objectBuffer.buffer,
        static_cast<uint32_t>(regions.size()), regions.data());
    memoryBarrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        shaderStages, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
}

void VulkanEngine::initCullPipeline()
{
    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pushRange.offset = 0;
    pushRange.size = sizeof(GPUCullPushConstants);

    VkPipelineLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    layoutInfo.setLayoutCount = 1;
    layoutInfo.pSetLayouts = &cullDescriptorLayout;
    layoutInfo.pushConstantRangeCount = 1;
    layoutInfo.pPushConstantRanges = &pushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &layoutInfo, nullptr, &cullPipelineLayout));

    cullPipeline = vkutil::createComputePipeline(device, "frustum_cull.comp", cullPipelineLayout);
}


// Draw state is pipeline + index buffer; materials are read through the object buffer, so sort by those.
// opaqueDrawIndices holds object ids.
void VulkanEngine::sortOpaqueDrawIndices()
{
    std::sort(opaqueDrawIndices.begin(), opaqueDrawIndices.end(), [&](const auto& iA, const auto& iB) {
        const GpuSceneObject& A = gpuObjects[iA];
        const GpuSceneObject& B = gpuObjects[iB];
        if (A.pipeline == B.pipeline) {
            return A.indexBuffer < B.indexBuffer;
        } else {
            return A.pipeline < B.pipeline;
        }
    });
}

// Builds this frame's transparent work: object ids far to near (squared distance of the world-space bounds center,
// the CPU path's metric), written to the slot's work buffer, plus the draw runs over that order. Opaque work is
// persistent (rebuildGpuScene). Runs before vkCmdBeginRendering.
// Returns the work item count (opaque + transparent); 0 means there is nothing to dispatch or draw.
uint32_t VulkanEngine::prepareGpuCulling()
{
	transparentRuns.clear();
	transparentDraws.clear();
	const glm::vec3 cameraPos = glm::vec3(glm::inverse(sceneData.view)[3]);

	for (uint32_t id : transparentObjectIds) {
		const GpuSceneObject& obj = gpuObjects[id];
		glm::vec3 center = glm::vec3(obj.world * glm::vec4(obj.bounds.origin, 1.f));
		const glm::vec3 delta = center - cameraPos;
		transparentDraws.emplace_back(glm::dot(delta, delta), id);
	}
	std::sort(transparentDraws.begin(), transparentDraws.end(), [](const auto& a, const auto& b) {
		return a.first > b.first;
	});

	const uint32_t transparentTotal = static_cast<uint32_t>(transparentDraws.size());
	if (transparentTotal > 0) {
		auto& frameData = getCurrentFrame();
		auto* work = static_cast<uint32_t*>(frameData.transparentWorkBuffer.allocation->GetMappedData());
		for (uint32_t slot = 0; slot < transparentTotal; slot++) {
			const uint32_t id = transparentDraws[slot].second;
			const GpuSceneObject& r = gpuObjects[id];
			work[slot] = id;
			if (transparentRuns.empty() || transparentRuns.back().pipeline != r.pipeline
				|| transparentRuns.back().indexBuffer != r.indexBuffer) {
				transparentRuns.push_back({ r.pipeline, r.indexBuffer, slot, 0, 0 });
			}
			transparentRuns.back().length++;
		}
		VK_CHECK(vmaFlushAllocation(allocator, frameData.transparentWorkBuffer.allocation, 0,
			sizeof(uint32_t) * transparentTotal));
	}

	return opaqueCount + transparentTotal;
}

// Publishes the counters of this slot's previous GPU-culled frame. beginFrame already waited for it, so the
// read does not stall. These stats therefore describe that earlier frame, not the one being recorded.
void VulkanEngine::collectGpuCullStats()
{
    FrameData& frame = getCurrentFrame();
    if (frame.cullStatsCandidates == 0) return;

    VK_CHECK(vmaInvalidateAllocation(allocator, frame.cullStatsReadback.allocation, 0, sizeof(GPUCullStats)));
    const auto* gpuStats = static_cast<const GPUCullStats*>(frame.cullStatsReadback.allocation->GetMappedData());
    stats.candidateSurfaces = frame.cullStatsCandidates;
    stats.culledSurfaces = frame.cullStatsCandidates - gpuStats->visibleSurfaces;
    stats.drawcallCount = static_cast<int>(gpuStats->visibleSurfaces);
    stats.triangleCount = static_cast<int>(gpuStats->visibleTriangles);
    frame.cullStatsCandidates = 0;
}

// Clears the counters, dispatches the culling shader over the opaque and transparent work items, makes its writes
// visible to the indirect draws, and copies the stats counters to the host-readable buffer.
void VulkanEngine::recordGpuCullDispatch(VkCommandBuffer cmd, uint32_t opaqueItems, uint32_t transparentItems)
{
    FrameData& frame = getCurrentFrame();
    const uint32_t workItems = opaqueItems + transparentItems;
    frame.cullStatsCandidates = workItems;

    auto memoryBarrier = [cmd](VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                               VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
        VkMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(cmd, &dependency);
    };

    // Counters live in device memory, so the shader's atomics never cross to host memory. Earlier uses of these
    // buffers belong to submissions beginFrame already waited for.
    vkCmdFillBuffer(cmd, frame.cullStatsBuffer.buffer, 0, sizeof(GPUCullStats), 0);
    if (!opaqueRuns.empty()) {
        vkCmdFillBuffer(cmd, frame.runCountBuffer.buffer, 0, sizeof(uint32_t) * opaqueRuns.size(), 0);
    }
    memoryBarrier(VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    GPUCullPushConstants push{};
    push.opaqueCount = opaqueItems;
    push.transparentCount = transparentItems;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cullPipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cullPipelineLayout, 0, 1, &frame.cullDescriptor, 0, nullptr);
    vkCmdPushConstants(cmd, cullPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);

    constexpr uint32_t cullWorkgroupSize = 64; // must equal numthreads in frustum_cull_comp.slang
    vkCmdDispatch(cmd, (workItems + cullWorkgroupSize - 1) / cullWorkgroupSize, 1, 1);

    // Shader writes -> indirect command and count reads by the draws recorded afterwards, and -> the stats copy.
    memoryBarrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);

    VkBufferCopy statsCopy{ 0, 0, sizeof(GPUCullStats) };
    vkCmdCopyBuffer(cmd, frame.cullStatsBuffer.buffer, frame.cullStatsReadback.buffer, 1, &statsCopy);
    // Copy -> host reads once the frame slot's timeline value has been waited on (collectGpuCullStats).
    memoryBarrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
}

namespace {

// Binds pipeline, material, index buffer and push constants for one surface; the caller issues the draw.
struct SurfaceBinder {
    VkCommandBuffer cmd;
    VkDescriptorSet globalDescriptor;
    VkExtent2D extent;
    MaterialPipeline* lastPipeline = nullptr;
    VkBuffer lastIndexBuffer = VK_NULL_HANDLE;

    void bindPipeline(MaterialPipeline* pipeline) {
        lastPipeline = pipeline;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->pipeline);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->layout, 0, 1,
            &globalDescriptor, 0, nullptr);

        VkViewport viewport = {};
        viewport.x = 0;
        viewport.y = 0;
        viewport.width = (float)extent.width;
        viewport.height = (float)extent.height;
        viewport.minDepth = 0.f;
        viewport.maxDepth = 1.f;
        vkCmdSetViewport(cmd, 0, 1, &viewport);

        VkRect2D scissor = {};
        scissor.offset.x = 0;
        scissor.offset.y = 0;
        scissor.extent = extent;
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    }

    void bind(MaterialPipeline* pipeline, VkBuffer indexBuffer) {
        if (pipeline != lastPipeline) {
            bindPipeline(pipeline);
        }
        if (indexBuffer != lastIndexBuffer) {
            lastIndexBuffer = indexBuffer;
            vkCmdBindIndexBuffer(cmd, indexBuffer, 0, VK_INDEX_TYPE_UINT32);
        }
    }

    // The editor guide pipeline replaces the mesh bindings; force a rebind afterwards.
    void invalidatePipeline() {
        lastPipeline = nullptr;
    }
};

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

} // namespace

void VulkanEngine::writeSceneData()
{
    FrameData& frame = getCurrentFrame();
    GPUSceneData* sceneUniformData = (GPUSceneData*)frame.sceneDataBuffer.allocation->GetMappedData();
    *sceneUniformData = sceneData;
    VK_CHECK(vmaFlushAllocation(allocator, frame.sceneDataBuffer.allocation, 0, sizeof(GPUSceneData)));
}

// CPU path: frustum test, state sort, one direct indexed draw per visible surface. firstInstance is the object id.
void VulkanEngine::drawGeometry(VkCommandBuffer cmd)
{
    const bool cpuCulling = cullMode == CullMode::Cpu;
    const auto frustumPlanes = cpuCulling
        ? learning::extractFrustumPlanes(sceneData.viewproj) : learning::FrustumPlanes{};
    const glm::vec3 cameraPos = glm::vec3(glm::inverse(sceneData.view)[3]);
    stats.candidateSurfaces = static_cast<uint32_t>(gpuObjects.size());

    opaqueDrawIndices.clear();
    transparentDraws.clear();
    for (uint32_t id = 0; id < gpuObjects.size(); id++) {
        const GpuSceneObject& obj = gpuObjects[id];
        glm::vec3 center;
        if (cpuCulling) {
            const auto bounds = learning::computeWorldBounds(
                obj.bounds.origin, obj.bounds.extents, obj.world);
            if (!learning::isBoxPotentiallyVisible(bounds.center, bounds.halfExtents, frustumPlanes))
                continue;
            center = bounds.center;
        } else {
            center = glm::vec3(obj.world * glm::vec4(obj.bounds.origin, 1.f));
        }
        if (!obj.transparent) {
            opaqueDrawIndices.push_back(id);
            continue;
        }
        const glm::vec3 delta = center - cameraPos;
        transparentDraws.emplace_back(glm::dot(delta, delta), id);
    }
    stats.culledSurfaces = stats.candidateSurfaces - static_cast<uint32_t>(
        opaqueDrawIndices.size() + transparentDraws.size());

    sortOpaqueDrawIndices();

    writeSceneData();
    FrameData& frame = getCurrentFrame();
    SurfaceBinder binder{ cmd, frame.globalDescriptor, drawExtent };

    stats.drawcallCount = 0;
    stats.triangleCount = 0;
    uint32_t drawCalls = 0;
    auto draw = [&](uint32_t objectId) {
        const GpuSceneObject& r = gpuObjects[objectId];
        binder.bind(r.pipeline, r.indexBuffer);
        stats.drawcallCount++;
        stats.triangleCount += r.indexCount / 3;
        vkCmdDrawIndexed(cmd, r.indexCount, 1, r.firstIndex, 0, objectId);
        drawCalls++;
    };

    setOpaqueState(cmd);
    for (auto objectId : opaqueDrawIndices) {
        draw(objectId);
    }
    // Guides use the opaque depth buffer, but do not occlude transparent models.
    editorGuides.draw(cmd, getCurrentFrame().globalDescriptor, sceneData.viewproj, drawExtent);
    binder.invalidatePipeline();

    setTransparentState(cmd);
    std::sort(transparentDraws.begin(), transparentDraws.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    for (auto& [distance, objectId] : transparentDraws) {
        draw(objectId);
    }
    stats.apiDrawCalls = drawCalls;
}

// GPU path. The compute pass (recorded before vkCmdBeginRendering) already wrote the compacted opaque records and
// run counters, and an instanceCount 0/1 command per transparent object. Opaque runs are persistent and drawn with
// indirect count over their compacted range. Transparent runs are consecutive surfaces that share pipeline and
// index buffer in this frame's far-to-near order; draws inside one multi-draw execute in order, so back-to-front
// order is preserved. Stats come from the shader's counters instead of being counted here; see collectGpuCullStats().
void VulkanEngine::drawGeometryGpuCulled(VkCommandBuffer cmd)
{
    writeSceneData();
    FrameData& frame = getCurrentFrame();
    SurfaceBinder binder{ cmd, frame.globalDescriptor, drawExtent };

    constexpr uint32_t commandStride = sizeof(VkDrawIndexedIndirectCommand);

    setOpaqueState(cmd);
    for (const GpuDrawRun& run : opaqueRuns) {
        binder.bind(run.pipeline, run.indexBuffer);
        vkCmdDrawIndexedIndirectCount(cmd, frame.compactedBuffer.buffer, commandStride * run.start,
            frame.runCountBuffer.buffer, sizeof(uint32_t) * run.countIndex, run.length, commandStride);
    }
    editorGuides.draw(cmd, frame.globalDescriptor, sceneData.viewproj, drawExtent);
    binder.invalidatePipeline();

    setTransparentState(cmd);
    for (const GpuDrawRun& run : transparentRuns) {
        binder.bind(run.pipeline, run.indexBuffer);
        vkCmdDrawIndexedIndirect(cmd, frame.transparentCommandBuffer.buffer, commandStride * run.start,
            run.length, commandStride);
    }
    stats.apiDrawCalls = static_cast<uint32_t>(opaqueRuns.size() + transparentRuns.size());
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
    sceneData.proj = glm::perspective(glm::radians(70.f),
        static_cast<float>(drawExtent.width) / static_cast<float>(drawExtent.height), 10000.f, 0.1f);
    sceneData.proj[1][1] *= -1;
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

    // The table is rebuilt before any frame records against it, so a scene replaced this frame is never drawn stale.
    if (gpuSceneVersion != sceneStructureVersion) {
        rebuildGpuScene();
    }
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
    initCullPipeline();

    meshPipelines.buildPipelines(this);
    editorGuides.init(device, gpuSceneDataDescriptorLayout, drawImage.imageFormat, depthImage.imageFormat);
}

void VulkanEngine::initDescriptors()
{
    // create a descriptor pool
    std::vector<DescriptorAllocator::PoolSizeRatio> sizes = {
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 3 },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1 },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 30 },
    };

    globalDescriptorAllocator.initPool(device, 100, sizes);

    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        drawImageDescriptorLayout = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT);
    }
    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(5, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        builder.addBinding(6, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(7, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        builder.addBinding(8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER);
        cullDescriptorLayout = builder.build(device, VK_SHADER_STAGE_COMPUTE_BIT);
    }
    {
        DescriptorLayoutBuilder builder;
        builder.addBinding(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        builder.addBinding(1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_GLOBAL_TEXTURES); // Global texture array
        builder.addBinding(2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER); // Per-surface object data

        // textures can be added while the other frame is still in flight
        VkDescriptorBindingFlags bindFlags[3] = { 0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0 };
        VkDescriptorSetLayoutBindingFlagsCreateInfo extendedInfo = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        extendedInfo.bindingCount = 3;
        extendedInfo.pBindingFlags = bindFlags;
        
        gpuSceneDataDescriptorLayout = builder.build(device, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, &extendedInfo, VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT);
    }


    drawImageDescriptors = globalDescriptorAllocator.allocate(device, drawImageDescriptorLayout);
    writeDrawImageDescriptor();

    for (int i = 0; i < FRAME_OVERLAP; i++) {
        frames[i].globalDescriptor = globalDescriptorAllocator.allocate(device, gpuSceneDataDescriptorLayout);
        frames[i].cullDescriptor = globalDescriptorAllocator.allocate(device, cullDescriptorLayout);
        frames[i].sceneDataBuffer = vkutil::createBuffer(allocator, sizeof(GPUSceneData), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
        frames[i].cullStatsBuffer = vkutil::createBuffer(allocator, sizeof(GPUCullStats),
            VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        frames[i].cullStatsReadback = vkutil::createBuffer(allocator, sizeof(GPUCullStats), VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT);
        writeStorageBuffer(device, frames[i].cullDescriptor, 2, frames[i].cullStatsBuffer.buffer);
        // The cull shader reads the frustum planes from the scene uniform buffer.
        VkDescriptorBufferInfo cullSceneInfo{};
        cullSceneInfo.buffer = frames[i].sceneDataBuffer.buffer;
        cullSceneInfo.offset = 0;
        cullSceneInfo.range = sizeof(GPUSceneData);

        VkWriteDescriptorSet cullSceneWrite{};
        cullSceneWrite.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        cullSceneWrite.dstSet = frames[i].cullDescriptor;
        cullSceneWrite.dstBinding = 5;
        cullSceneWrite.descriptorCount = 1;
        cullSceneWrite.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        cullSceneWrite.pBufferInfo = &cullSceneInfo;
        vkUpdateDescriptorSets(device, 1, &cullSceneWrite, 0, nullptr);

        VkDescriptorBufferInfo bufInfo{};
        bufInfo.buffer = frames[i].sceneDataBuffer.buffer;
        bufInfo.offset = 0;
        bufInfo.range = sizeof(GPUSceneData);

        VkWriteDescriptorSet write{};
        write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        write.dstSet = frames[i].globalDescriptor;
        write.dstBinding = 0;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &bufInfo;

        vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
    }
    rebuildGpuScene();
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

	VkDescriptorSetLayoutBinding bindings[] = { drawBind, postBind };

	VkDescriptorSetLayoutCreateInfo layoutInfo{};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR; 
	layoutInfo.bindingCount = 2;
	layoutInfo.pBindings = bindings;

	VK_CHECK(vkCreateDescriptorSetLayout(device, &layoutInfo, nullptr, &postProcessImageLayout));

	VkPipelineLayoutCreateInfo pipelineLayoutInfo = vkinit::pipelineLayoutCreateInfo();
	pipelineLayoutInfo.setLayoutCount = 1;
	pipelineLayoutInfo.pSetLayouts = &postProcessImageLayout;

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
    VkDescriptorImageInfo imageInfo{};
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    imageInfo.imageView = view;
    imageInfo.sampler = sampler;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstBinding = 1;
    write.dstArrayElement = index;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.descriptorCount = 1;
    write.pImageInfo = &imageInfo;

    VkWriteDescriptorSet writes[FRAME_OVERLAP];
    for (int i = 0; i < FRAME_OVERLAP; i++) {
        writes[i] = write;
        writes[i].dstSet = frames[i].globalDescriptor;
    }
    vkUpdateDescriptorSets(device, FRAME_OVERLAP, writes, 0, nullptr);
    globalTextureSlots[{ view, sampler }] = index;
    return index;
}

void VulkanEngine::forgetGlobalTexture(VkImageView view)
{
    // Leave descriptor slots untouched: submitted draws may still reference them.
    std::erase_if(globalTextureSlots, [view](const auto& entry) { return entry.first.first == view; });
}

void VulkanEngine::forgetGlobalSampler(VkSampler sampler)
{
    std::erase_if(globalTextureSlots, [sampler](const auto& entry) { return entry.first.second == sampler; });
}
