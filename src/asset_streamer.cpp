#include "asset_streamer.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include <fmt/format.h>
#include <taskflow/taskflow.hpp>

#include "stb_image.h"

#include "model/dds.h"
#include "vk_engine.h"
#include "vk_images.h"
#include "vk_loader.h"
#include <vk_resources.h>

namespace {

// Cap on copy bytes recorded into one frame; a single item larger than this is allowed alone.
constexpr size_t kUploadBytesPerFrame = size_t(32) << 20;
// Cap on live staging memory; a single item larger than this is allowed when nothing else is live.
constexpr size_t kStagingBudgetBytes = size_t(512) << 20;

bool hasDdsExtension(const std::string& path) {
    const std::string ext = std::filesystem::path(path).extension().string();
    return ext.size() == 4 && std::tolower((unsigned char)ext[1]) == 'd' &&
           std::tolower((unsigned char)ext[2]) == 'd' && std::tolower((unsigned char)ext[3]) == 's';
}

VkBufferImageCopy mipRegion(size_t bufferOffset, uint32_t level, uint32_t width, uint32_t height) {
    VkBufferImageCopy region{};
    region.bufferOffset = bufferOffset;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = level;
    region.imageSubresource.baseArrayLayer = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent = {width, height, 1};
    return region;
}

}  // namespace

AssetStreamer::AssetStreamer() = default;

AssetStreamer::~AssetStreamer() { shutdown(); }

void AssetStreamer::init(VulkanEngine* owner) {
    engine = owner;
    whiteTexture = engine->addGlobalTexture(engine->whiteImage.imageView, engine->defaultSamplerLinear);
    unsigned int hardware = std::thread::hardware_concurrency();
    if (hardware == 0) hardware = 4;
    const unsigned int workers = std::clamp(hardware - 1, 2u, 8u);
    executor = std::make_unique<tf::Executor>(workers);
}

void AssetStreamer::shutdown() {
    if (!executor) return;

    {
        // Set under the mutex so a worker between its predicate check and its wait cannot miss the wake-up.
        std::lock_guard lock(stagingMutex);
        stopping = true;
    }
    stagingCv.notify_all();
    // An Assimp import cannot be interrupted, so this waits for a running one; queued jobs return immediately.
    executor->wait_for_all();
    executor.reset();

    {
        std::lock_guard lock(resultMutex);
        parseResults.clear();
        textureResults.clear();
    }
    usedStaging.clear();
    jobs.clear();
}

bool AssetStreamer::requestLoad(const std::string& key) {
    if (isLoading(key)) {
        fmt::println("Already loading {}", key);
        return false;
    }

    const uint64_t jobId = nextJobId++;
    auto job = std::make_unique<LoadJob>();
    job->key = key;
    job->started = std::chrono::steady_clock::now();
    jobs.emplace(jobId, std::move(job));

    // A plain [key] capture would be const, so moving the lambda would copy the string.
    executor->silent_async([this, jobId, key = std::string(key)] { runImport(jobId, key); });
    return true;
}

bool AssetStreamer::isLoading(const std::string& key) const {
    return std::any_of(jobs.begin(), jobs.end(), [&](const auto& entry) { return entry.second->key == key; });
}

std::vector<AssetLoadStatus> AssetStreamer::status() const {
    std::vector<AssetLoadStatus> out;
    out.reserve(jobs.size());
    for (const auto& [id, job] : jobs) {
        out.push_back({std::filesystem::path(job->key).filename().string(), job->importing, job->texturesDone,
                       job->texturesTotal});
    }
    return out;
}

bool AssetStreamer::acquireStaging(size_t bytes) {
    std::unique_lock lock(stagingMutex);
    stagingCv.wait(lock,
                   [&] { return stopping.load() || liveStaging == 0 || liveStaging + bytes <= kStagingBudgetBytes; });
    if (stopping) return false;
    liveStaging += bytes;
    return true;
}

void AssetStreamer::releaseStaging(size_t bytes) {
    {
        std::lock_guard lock(stagingMutex);
        liveStaging -= bytes;
    }
    stagingCv.notify_all();
}

// ---------------------------------------------------------------------------------------------------------------------
// Workers
// ---------------------------------------------------------------------------------------------------------------------

void AssetStreamer::runImport(uint64_t jobId, const std::string& key) {
    if (stopping) return;

    ParseResult result;
    result.jobId = jobId;
    result.import = importModel(key);

    if (result.import && !result.import->vertices.empty()) {
        SceneImport& import = *result.import;
        const size_t vertexBytes = import.vertices.size() * sizeof(Vertex);
        const size_t indexBytes = import.indices.size() * sizeof(uint32_t);
        if (!acquireStaging(vertexBytes + indexBytes)) return;

        VmaAllocator allocator = engine->allocator;
        result.buffers.vertexBuffer =
            vkutil::createBuffer(allocator, vertexBytes,
                                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
        VkBufferDeviceAddressInfo addressInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                              .buffer = result.buffers.vertexBuffer.buffer};
        result.buffers.vertexBufferAddress = vkGetBufferDeviceAddress(engine->device, &addressInfo);
        result.buffers.indexBuffer = vkutil::createBuffer(
            allocator, indexBytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);

        result.staging = vkutil::createBuffer(allocator, vertexBytes + indexBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                              vkutil::HOST_WRITE_MAPPED);
        auto* mapped = static_cast<char*>(result.staging.info.pMappedData);
        memcpy(mapped, import.vertices.data(), vertexBytes);
        memcpy(mapped + vertexBytes, import.indices.data(), indexBytes);
        VK_CHECK(vmaFlushAllocation(allocator, result.staging.allocation, 0, VK_WHOLE_SIZE));
        result.vertexBytes = vertexBytes;
        result.indexBytes = indexBytes;

        import.vertices.clear();
        import.vertices.shrink_to_fit();
        import.indices.clear();
        import.indices.shrink_to_fit();
    }

    std::lock_guard lock(resultMutex);
    parseResults.push_back(std::move(result));
}

void AssetStreamer::runTexture(uint64_t jobId, uint32_t index, const TextureRequest& request) {
    if (stopping) return;

    TextureResult result;
    result.jobId = jobId;
    result.textureIndex = index;
    result.key = request.key;

    const DecodeStatus status = decodeTexture(request, result);
    if (status == DecodeStatus::Stopped) return;
    if (status == DecodeStatus::Failed) {
        fmt::println("Failed to load texture {}", request.key);
        result.image.reset();
        result.staging = {};
        if (result.stagingBytes > 0) releaseStaging(result.stagingBytes);
        result.stagingBytes = 0;
        result.regions.clear();
    }

    std::lock_guard lock(resultMutex);
    textureResults.push_back(std::move(result));
}

AssetStreamer::DecodeStatus AssetStreamer::decodeTexture(const TextureRequest& request, TextureResult& result) {
    VulkanEngine* e = engine;

    if (!request.filePath.empty() && hasDdsExtension(request.filePath)) {
        std::ifstream file(request.filePath, std::ios::binary | std::ios::ate);
        if (!file) return DecodeStatus::Failed;
        const size_t fileSize = static_cast<size_t>(file.tellg());

        unsigned char header[DDS_MAX_HEADER_SIZE];
        const size_t headerSize = std::min(fileSize, DDS_MAX_HEADER_SIZE);
        file.seekg(0);
        if (!file.read(reinterpret_cast<char*>(header), static_cast<std::streamsize>(headerSize)))
            return DecodeStatus::Failed;

        auto dds = parseDds(header, headerSize, fileSize);
        if (!dds) {
            fmt::println("Unsupported or corrupt DDS texture (only 2D BC1-BC5/BC7 are supported) {}", request.filePath);
            return DecodeStatus::Failed;
        }

        if (!acquireStaging(fileSize)) return DecodeStatus::Stopped;
        result.stagingBytes = fileSize;
        result.staging =
            vkutil::createBuffer(e->allocator, fileSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);

        file.clear();
        file.seekg(0);
        if (!file.read(static_cast<char*>(result.staging.info.pMappedData), static_cast<std::streamsize>(fileSize))) {
            return DecodeStatus::Failed;
        }
        VK_CHECK(vmaFlushAllocation(e->allocator, result.staging.allocation, 0, VK_WHOLE_SIZE));

        result.image = vkutil::createImageWithMips(
            e->device, e->allocator, {dds->width, dds->height, 1}, ddsVkFormat(dds->format, request.srgb),
            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, static_cast<uint32_t>(dds->mips.size()));
        for (uint32_t level = 0; level < dds->mips.size(); level++) {
            const DdsMip& mip = dds->mips[level];
            result.regions.push_back(mipRegion(mip.offset, level, mip.width, mip.height));
        }
        result.generateMips = false;
        return DecodeStatus::Ok;
    }

    int width = 0, height = 0, channels = 0;
    unsigned char* pixels = nullptr;
    bool fromStbi = true;
    if (!request.filePath.empty()) {
        pixels = stbi_load(request.filePath.c_str(), &width, &height, &channels, 4);
    } else if (!request.encoded.empty()) {
        pixels = stbi_load_from_memory(request.encoded.data(), static_cast<int>(request.encoded.size()), &width,
                                       &height, &channels, 4);
    } else if (!request.rgba.empty()) {
        pixels = const_cast<unsigned char*>(request.rgba.data());
        width = static_cast<int>(request.rgbaWidth);
        height = static_cast<int>(request.rgbaHeight);
        fromStbi = false;
    }
    if (!pixels || width <= 0 || height <= 0) {
        if (pixels && fromStbi) stbi_image_free(pixels);
        return DecodeStatus::Failed;
    }

    const size_t bytes = size_t(width) * size_t(height) * 4;
    if (!acquireStaging(bytes)) {
        if (fromStbi) stbi_image_free(pixels);
        return DecodeStatus::Stopped;
    }
    result.stagingBytes = bytes;
    result.staging =
        vkutil::createBuffer(e->allocator, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vkutil::HOST_WRITE_MAPPED);
    memcpy(result.staging.info.pMappedData, pixels, bytes);
    VK_CHECK(vmaFlushAllocation(e->allocator, result.staging.allocation, 0, VK_WHOLE_SIZE));
    if (fromStbi) stbi_image_free(pixels);

    const bool mipmapped = width > 2 && height > 2;
    result.image = vkutil::createImage(
        e->device, e->allocator, {(uint32_t)width, (uint32_t)height, 1},
        request.srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM,
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, mipmapped);
    result.regions.push_back(mipRegion(0, 0, (uint32_t)width, (uint32_t)height));
    result.generateMips = mipmapped;
    return DecodeStatus::Ok;
}

// ---------------------------------------------------------------------------------------------------------------------
// Main thread
// ---------------------------------------------------------------------------------------------------------------------

bool AssetStreamer::onImported(ParseResult& result) {
    auto found = jobs.find(result.jobId);
    if (found == jobs.end()) return true;
    LoadJob& job = *found->second;

    if (!result.import) {
        fmt::println("Failed to load model {}", job.key);
        jobs.erase(found);
        return true;
    }
    SceneImport& import = *result.import;

    // Check for every slot before reserving any, so a load that does not fit leaves nothing behind.
    const auto sampled = sampledTextures(import);
    switch (engine->textureSlots.room(static_cast<int>(sampled.size()), engine->completedTimelineValue())) {
        case TextureSlotPool::Room::Now:
            break;
        case TextureSlotPool::Room::Later:
            return false;
        case TextureSlotPool::Room::Never:
            fmt::println("Cannot load {}: it needs {} texture slots, more than are free (limit {})", job.key,
                         sampled.size(), MAX_GLOBAL_TEXTURES);
            releaseStaging(result.vertexBytes + result.indexBytes);
            jobs.erase(found);
            return true;
    }

    auto scene = std::make_shared<LoadedScene>();
    scene->owner = engine;
    scene->lights = std::move(import.lights);
    scene->unitsPerMeter = import.unitsPerMeter;

    // Materials: constants carry the texture slots, which start out bound to placeholders.
    const size_t materialCount = import.materials.size();
    scene->materialDataBuffer = vkutil::createBuffer(
        engine->allocator, sizeof(GPUGLTFMaterial) * materialCount,
        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, vkutil::HOST_WRITE_MAPPED);
    VkBufferDeviceAddressInfo addressInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
                                          .buffer = scene->materialDataBuffer.buffer};
    const VkDeviceAddress materialBufferAddress = vkGetBufferDeviceAddress(engine->device, &addressInfo);
    auto* constantsOut = static_cast<GPUGLTFMaterial*>(scene->materialDataBuffer.info.pMappedData);

    job.textureRoles.reserve(import.textures.size());
    for (const TextureRequest& request : import.textures) {
        job.textureRoles.push_back(request.role);
    }
    job.textureSlots.resize(import.textures.size());

    std::map<std::pair<int, SamplerDesc>, int> slotForTexture;
    for (const auto& texture : sampled) {
        const auto& [textureIndex, samplerDesc] = texture;
        const VkSampler sampler = engine->materialSampler(samplerDesc);
        VkImageView placeholder = engine->greyImage.imageView;
        switch (import.textures[textureIndex].role) {
            case TextureRole::Color:
                placeholder = engine->greyImage.imageView;
                break;
            case TextureRole::MetalRough:
                placeholder = engine->neutralOrmImage.imageView;
                break;
            case TextureRole::Normal:
                placeholder = engine->flatNormalImage.imageView;
                break;
            case TextureRole::Emissive:
                placeholder = engine->blackImage.imageView;
                break;
            case TextureRole::Scalar:
                placeholder = engine->whiteImage.imageView;
                break;
        }
        const int slot = engine->reserveGlobalTexture(placeholder, sampler);
        slotForTexture.emplace(texture, slot);
        job.textureSlots[textureIndex].push_back({slot, sampler});
        scene->textureSlots.push_back(slot);
    }
    // `missing` when the material has no such texture.
    const auto slotFor = [&](const MaterialTexture& texture, int missing) {
        return texture.index >= 0 ? slotForTexture.at({texture.index, texture.sampler}) : missing;
    };

    std::vector<std::shared_ptr<GLTFMaterial>> materials;
    materials.reserve(materialCount);
    for (size_t i = 0; i < materialCount; i++) {
        const MaterialImport& material = import.materials[i];
        GPUGLTFMaterial constants = material.constants;
        constants.colorTexID = slotFor(material.colorTexture, whiteTexture);
        constants.metalRoughTexID = slotFor(material.metalRoughTexture, whiteTexture);
        constants.normalTexID = slotFor(material.normalTexture, -1);
        constants.emissiveTexID = slotFor(material.emissiveTexture, -1);
        constants.metallicTexID = slotFor(material.metallicTexture, -1);
        constants.roughnessTexID = slotFor(material.roughnessTexture, -1);
        constants.aoTexID = slotFor(material.aoTexture, -1);
        constantsOut[i] = constants;

        auto newMat = std::make_shared<GLTFMaterial>();
        const bool blend = constants.flags & MATERIAL_FLAG_ALPHA_BLEND;
        newMat->data.passType = blend ? MaterialPass::Transparent : MaterialPass::MainColor;
        newMat->data.pipeline = engine->meshPipelines.select(blend, constants.flags & MATERIAL_FLAG_TWO_SIDED);
        newMat->data.materialBuffer = materialBufferAddress + i * sizeof(GPUGLTFMaterial);
        materials.push_back(newMat);
        std::string name = material.name.empty() ? "material" + std::to_string(i) : material.name;
        while (scene->materials.contains(name)) name += "#" + std::to_string(i);
        scene->materials[name] = newMat;
    }
    VK_CHECK(vmaFlushAllocation(engine->allocator, scene->materialDataBuffer.allocation, 0, VK_WHOLE_SIZE));

    // Meshes share one buffer pair.
    std::shared_ptr<GPUMeshBuffers> meshBuffers;
    if (result.vertexBytes > 0) {
        meshBuffers = std::make_shared<GPUMeshBuffers>(std::move(result.buffers));
    }
    std::vector<std::shared_ptr<MeshAsset>> meshAssets;
    meshAssets.reserve(import.meshes.size());
    for (size_t i = 0; i < import.meshes.size(); i++) {
        const MeshImport& meshImport = import.meshes[i];
        auto meshAsset = std::make_shared<MeshAsset>();
        meshAsset->name = meshImport.name;
        meshAsset->meshBuffers = meshBuffers;
        for (const SurfaceImport& surfaceImport : meshImport.surfaces) {
            GeoSurface surface;
            surface.startIndex = surfaceImport.startIndex;
            surface.count = surfaceImport.count;
            surface.bounds = surfaceImport.bounds;
            surface.material = materials[surfaceImport.material];
            meshAsset->surfaces.push_back(std::move(surface));
        }
        meshAssets.push_back(meshAsset);
        scene->meshes[meshAsset->name + "_" + std::to_string(i)] = meshAsset;
    }

    scene->nodes.reserve(import.nodes.size());
    for (const NodeImport& source : import.nodes) {
        std::shared_ptr<Node> node;
        if (source.mesh >= 0) {
            auto meshNode = std::make_shared<MeshNode>();
            meshNode->mesh = meshAssets[source.mesh];
            node = std::move(meshNode);
        } else {
            node = std::make_shared<Node>();
        }
        node->name = source.name;
        node->localTransform = source.local;
        node->worldTransform = source.world;
        if (source.parent >= 0) {
            node->parent = scene->nodes[source.parent];
            scene->nodes[source.parent]->children.push_back(node);
        } else {
            scene->topNodes.push_back(node);
        }
        scene->nodes.push_back(std::move(node));
    }

    job.scene = scene;
    job.importing = false;
    job.vertexBytes = result.vertexBytes;
    job.indexBytes = result.indexBytes;
    job.geometryStaging = std::move(result.staging);
    if (meshBuffers) {
        job.vertexDst = meshBuffers->vertexBuffer.buffer;
        job.indexDst = meshBuffers->indexBuffer.buffer;
    }
    job.geometryRecorded = (job.vertexBytes == 0);
    job.texturesTotal = static_cast<uint32_t>(import.textures.size());

    for (size_t i = 0; i < import.textures.size(); i++) {
        auto request = std::make_shared<TextureRequest>(std::move(import.textures[i]));
        const uint64_t jobId = result.jobId;
        executor->silent_async([this, jobId, i, request] { runTexture(jobId, static_cast<uint32_t>(i), *request); });
    }
    return true;
}

void AssetStreamer::update() {
    std::deque<ParseResult> imported;
    {
        std::lock_guard lock(resultMutex);
        imported.swap(parseResults);
    }
    for (ParseResult& result : imported) {
        if (!onImported(result)) {
            std::lock_guard lock(resultMutex);
            parseResults.push_back(std::move(result));
        }
    }

    for (auto& [id, job] : jobs) {
        if (!job->importing && job->geometryRecorded && !job->registered) {
            engine->setScene(job->key, job->scene);
            job->registered = true;
        }
    }

    for (auto it = jobs.begin(); it != jobs.end();) {
        LoadJob& job = *it->second;
        if (job.registered && job.texturesDone == job.texturesTotal) {
            const double seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - job.started).count();
            fmt::println("Loaded {} in {:.2f}s ({} textures)", job.key, seconds, job.texturesTotal);
            it = jobs.erase(it);
        } else {
            ++it;
        }
    }
}

void AssetStreamer::retire(uint64_t completedTimelineValue) {
    while (const std::optional<UsedStaging> staging = usedStaging.pop(completedTimelineValue)) {
        releaseStaging(staging->bytes);
    }
}

void AssetStreamer::recordUploads(VkCommandBuffer cmd) {
    size_t recorded = 0;
    // The value this frame's submit signals.
    const uint64_t retireValue = engine->timelineValue + 1;

    // Geometry first.
    for (auto& [id, jobPtr] : jobs) {
        LoadJob& job = *jobPtr;
        if (job.importing || job.geometryRecorded) continue;
        if (recorded >= kUploadBytesPerFrame) break;

        const size_t total = job.vertexBytes + job.indexBytes;
        const size_t begin = job.geometryCopied;
        const size_t end = begin + std::min(total - begin, kUploadBytesPerFrame - recorded);

        if (begin < job.vertexBytes) {
            VkBufferCopy copy{begin, begin, std::min(end, job.vertexBytes) - begin};
            vkCmdCopyBuffer(cmd, job.geometryStaging.buffer, job.vertexDst, 1, &copy);
        }
        if (end > job.vertexBytes) {
            const size_t indexBegin = std::max(begin, job.vertexBytes);
            VkBufferCopy copy{indexBegin, indexBegin - job.vertexBytes, end - indexBegin};
            vkCmdCopyBuffer(cmd, job.geometryStaging.buffer, job.indexDst, 1, &copy);
        }
        recorded += end - begin;
        job.geometryCopied = end;

        // Every chunk is made visible, since chunks land in different submits.
        vkutil::memoryBarrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                              VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

        if (end == total) {
            usedStaging.push(retireValue, {std::move(job.geometryStaging), total});
            job.geometryRecorded = true;
        }
    }

    // Then textures.
    for (;;) {
        TextureResult result;
        {
            std::lock_guard lock(resultMutex);
            if (textureResults.empty()) break;
            if (recorded > 0 && recorded + textureResults.front().stagingBytes > kUploadBytesPerFrame) break;
            result = std::move(textureResults.front());
            textureResults.pop_front();
        }

        auto found = jobs.find(result.jobId);
        if (found == jobs.end()) continue;
        LoadJob& job = *found->second;

        if (result.image) {
            AllocatedImage& image = *result.image;
            vkutil::transitionImageForTransferDst(cmd, image.image, VK_IMAGE_LAYOUT_UNDEFINED,
                                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            vkCmdCopyBufferToImage(cmd, result.staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   static_cast<uint32_t>(result.regions.size()), result.regions.data());
            if (result.generateMips) {
                vkutil::generateMipmaps(cmd, image.image,
                                        VkExtent2D{image.imageExtent.width, image.imageExtent.height});
            } else {
                vkutil::transitionImageForShaderSampling(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }

            const VkImageView view = image.imageView;
            for (const auto& [slot, sampler] : job.textureSlots[result.textureIndex]) {
                engine->retargetGlobalTexture(slot, view, sampler);
            }
            job.scene->images[result.key] = std::move(image);
            usedStaging.push(retireValue, {std::move(result.staging), result.stagingBytes});
            recorded += result.stagingBytes;
        } else if (job.textureRoles[result.textureIndex] == TextureRole::Color) {
            for (const auto& [slot, sampler] : job.textureSlots[result.textureIndex]) {
                engine->retargetGlobalTexture(slot, engine->errorCheckerboardImage.imageView, sampler);
            }
        }
        job.texturesDone++;
    }
}
