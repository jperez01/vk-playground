//
// Created by jperez01 on 23/07/2025.
//

#include "ui.h"
#include "orientation_widget.h"
#include "transform_gizmo.h"

#include "imgui.h"
#include "imgui_internal.h"
#include "vk_engine.h"
#include "vk_loader.h"
#include "nfd.h"
#include "fmt/std.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <unordered_map>
#include "scene_picking.h"
#include <vector>


std::optional<std::string> openFileDialog()
{
    nfdopendialogu8args_t args = {};
    nfdu8char_t *outPath;
    nfdresult_t result = NFD_OpenDialogU8_With(&outPath, &args);

    if (result == NFD_OKAY) {
        std::string path(outPath);
        NFD_FreePath(outPath);
        return path;
    }
    if (result == NFD_CANCEL) {
        fmt::println("User cancelled the file search.");
    } else {
        fmt::println("Failed to open dialogue with error {}", NFD_GetError());
    }

    return std::nullopt;
}

namespace {
struct FileEntry {
    std::string path;
    std::string name;
    std::string format;
    std::weak_ptr<LoadedScene> scene;
    std::unordered_map<const Node*, std::string> nodeNames;
};

struct StatsSnapshot {
    EngineStats counters;
    std::array<float, static_cast<size_t>(GpuPass::Count)> gpuPassMs{};
    float gpuTotalMs = 0.f;
    std::optional<float> cullDispatchMs;
    CullMode mode;
    std::chrono::steady_clock::time_point nextRefresh;
};

struct EditorState {
    bool sceneOpen = true;
    bool filesOpen = true;
    bool statsOpen = true;
    bool postProcessingOpen = true;
    bool lightsOpen = true;
    bool resetLayout = false;
    bool focusPrimaryPanes = false;
    std::vector<FileEntry> files;
    std::string selectedFile;
    std::string pendingSelection;
    bool pickPressValid = false;
    std::weak_ptr<Node> selectedNode;
    Editor::TransformGizmo transformGizmo;
    std::optional<StatsSnapshot> statsSnapshot;
};

EditorState state;

// Rebuild presentation data only when a scene is added, removed, or replaced.
void syncFiles(const VulkanEngine& engine)
{
    bool changed = state.files.size() != engine.loadedScenes.size();
    for (const auto& file : state.files) {
        const auto it = engine.loadedScenes.find(file.path);
        if (it == engine.loadedScenes.end() || file.scene.lock() != it->second) {
            changed = true;
            break;
        }
    }
    if (!changed) return;

    state.selectedNode.reset();
    state.files.clear();
    for (const auto& [path, scene] : engine.loadedScenes) {
        const std::filesystem::path source(path);
        FileEntry file{path, source.filename().string(), source.extension().string(), scene, {}};
        for (const auto& [name, node] : scene->nodes) {
            file.nodeNames.try_emplace(node.get(), name);
        }
        state.files.push_back(std::move(file));
    }
    std::sort(state.files.begin(), state.files.end(), [](const FileEntry& a, const FileEntry& b) {
        return a.path < b.path;
    });
    const auto selected = std::find_if(state.files.begin(), state.files.end(), [](const FileEntry& file) {
        return file.path == state.selectedFile;
    });
    if (selected == state.files.end()) {
        state.selectedFile = state.files.empty() ? std::string{} : state.files.front().path;
    }
}

constexpr ImVec2 minimumViewportSize(320.f, 240.f);

void reserveViewportSize(ImGuiDockNode* node, ImVec2 minimum)
{
    ImGuiDockNode* parent = node->ParentNode;
    if (!parent) return;
    ImGuiDockNode* sibling = parent->ChildNodes[parent->ChildNodes[0] == node ? 1 : 0];
    const int axis = parent->SplitAxis;
    const float separator = ImGui::GetStyle().DockingSeparatorSize;
    const float paneMinimum = ImGui::GetStyle().WindowMinSize[axis];
    ImVec2 parentMinimum = minimum;
    if (sibling->IsVisible)
        parentMinimum[axis] += paneMinimum + separator;
    reserveViewportSize(parent, parentMinimum);

    if (!sibling->IsVisible) return;
    const float available = std::max(0.f, parent->Size[axis] - separator);
    const float required = std::min(minimum[axis], std::max(0.f, available - paneMinimum));
    if (node->Size[axis] >= required) return;

    node->SizeRef[axis] = required;
    sibling->SizeRef[axis] = available - required;
    node->WantLockSizeOnce = sibling->WantLockSizeOnce = false;
    ImGui::DockNodeTreeUpdatePosSize(parent, parent->Pos, parent->Size, nullptr);
}

ImGuiID drawDockspace()
{
    const ImGuiID id = ImGui::GetID("EditorDockspace");
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    if (state.resetLayout || !ImGui::DockBuilderGetNode(id)) {
        ImGui::DockBuilderRemoveNode(id);
        ImGui::DockBuilderAddNode(id, ImGuiDockNodeFlags_DockSpace);
        ImGui::DockBuilderSetNodeSize(id, viewport->WorkSize);
        ImGuiID center = id;
        const ImGuiID left = ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.22f, nullptr, &center);
        const ImGuiID right = ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.30f, nullptr, &center);
        ImGui::DockBuilderDockWindow("Scene", left);
        ImGui::DockBuilderDockWindow("Files / Inspector", right);
        ImGui::DockBuilderDockWindow("Stats", left);
        ImGui::DockBuilderDockWindow("Post-processing", right);
        ImGui::DockBuilderDockWindow("Lights", right);
        ImGui::DockBuilderFinish(id);
        state.focusPrimaryPanes = true;
        if (state.resetLayout) {
            state.sceneOpen = state.filesOpen = state.statsOpen = state.postProcessingOpen = state.lightsOpen = true;
        }
        state.resetLayout = false;
    }
    ImGui::DockSpaceOverViewport(id, viewport, ImGuiDockNodeFlags_PassthruCentralNode);
    if (auto* center = ImGui::DockBuilderGetCentralNode(id))
        reserveViewportSize(center, minimumViewportSize);
    return id;
}

const char* nodeName(const FileEntry& file, const Node& node)
{
    const auto it = file.nodeNames.find(&node);
    return it == file.nodeNames.end() || it->second.empty() ? "(unnamed node)" : it->second.c_str();
}

void drawNode(const FileEntry& file, const std::shared_ptr<Node>& node)
{
    ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth;
    if (node->children.empty()) flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
    if (state.selectedFile == file.path && state.selectedNode.lock() == node) {
        flags |= ImGuiTreeNodeFlags_Selected;
    }
    const bool open = ImGui::TreeNodeEx(node.get(), flags, "%s", nodeName(file, *node));
    if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
        state.selectedFile = file.path;
        state.selectedNode = node;
        state.filesOpen = true;
        state.focusPrimaryPanes = true;
    }
    if (open && !node->children.empty()) {
        for (const auto& child : node->children) drawNode(file, child);
        ImGui::TreePop();
    }
}

void drawScene()
{
    if (!state.sceneOpen) return;
    if (state.focusPrimaryPanes) ImGui::SetNextWindowFocus();
    if (ImGui::Begin("Scene", &state.sceneOpen)) {
        if (state.files.empty()) ImGui::TextDisabled("No scenes loaded. Use File > Load.");
        for (const auto& file : state.files) {
            const auto scene = file.scene.lock();
            if (!scene) continue;
            ImGui::PushID(file.path.c_str());
            const bool open = ImGui::TreeNodeEx("scene", ImGuiTreeNodeFlags_DefaultOpen |
                ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_SpanAvailWidth, "%s", file.name.c_str());
            if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
                state.selectedFile = file.path;
                state.selectedNode.reset();
            }
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", file.path.c_str());
            if (open) {
                for (const auto& node : scene->topNodes) drawNode(file, node);
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
    }
    ImGui::End();
}

void drawMatrix(const char* label, const glm::mat4& matrix)
{
    if (ImGui::TreeNode(label)) {
        for (int row = 0; row < 4; ++row) {
            ImGui::Text("% .3f  % .3f  % .3f  % .3f",
                matrix[0][row], matrix[1][row], matrix[2][row], matrix[3][row]);
        }
        ImGui::TreePop();
    }
}

void drawFiles()
{
    if (!state.filesOpen) return;
    if (state.focusPrimaryPanes) ImGui::SetNextWindowFocus();
    if (ImGui::Begin("Files / Inspector", &state.filesOpen)) {
        ImGui::SeparatorText("Loaded files");
        const float listHeight = std::clamp(ImGui::GetContentRegionAvail().y * 0.30f, 60.0f, 180.0f);
        if (ImGui::BeginChild("FileList", ImVec2(0, listHeight), ImGuiChildFlags_Borders)) {
            for (const auto& file : state.files) {
                ImGui::PushID(file.path.c_str());
                if (ImGui::Selectable(file.name.c_str(), state.selectedFile == file.path)) {
                    state.selectedFile = file.path;
                    state.selectedNode.reset();
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", file.path.c_str());
                ImGui::PopID();
            }
            if (state.files.empty()) ImGui::TextDisabled("Use File > Load to import a model.");
        }
        ImGui::EndChild();
        for (const auto& file : state.files) {
            if (file.path != state.selectedFile) continue;
            const auto scene = file.scene.lock();
            if (!scene) break;
            ImGui::SeparatorText("Source file");
            ImGui::TextWrapped("%s", file.path.c_str());
            ImGui::Text("Format: %s", file.format.empty() ? "unknown" : file.format.c_str());
            ImGui::Text("Nodes: %zu", scene->nodes.size());
            ImGui::Text("Meshes: %zu", scene->meshes.size());
            ImGui::Text("Materials: %zu", scene->materials.size());
            ImGui::Text("Textures: %zu", scene->images.size());
            if (const auto node = state.selectedNode.lock()) {
                ImGui::SeparatorText("Selected node");
                ImGui::TextWrapped("%s", nodeName(file, *node));
                ImGui::Text("Children: %zu", node->children.size());
                drawMatrix("Local transform", node->localTransform);
                drawMatrix("World transform", node->worldTransform);
                if (const auto meshNode = std::dynamic_pointer_cast<MeshNode>(node); meshNode && meshNode->mesh) {
                    const auto& mesh = *meshNode->mesh;
                    ImGui::TextWrapped("Mesh: %s", mesh.name.c_str());
                    ImGui::Text("Surfaces: %zu", mesh.surfaces.size());
                    uint64_t indices = 0;
                    for (const auto& surface : mesh.surfaces) indices += surface.count;
                    ImGui::Text("Triangles: %llu", static_cast<unsigned long long>(indices / 3));
                }
            }
            break;
        }
    }
    ImGui::End();
}

const StatsSnapshot* refreshStats(const VulkanEngine& engine, std::chrono::steady_clock::time_point now)
{
    // The UI runs before geometry recording. Wait for the selected mode's first result;
    // GPU visibility counters are collected when the first submitted slot is reused.
    const auto mode = engine.cullMode;
    const auto samples = engine.stats.geometryRecordSamples;
    if (mode != engine.geometryRecordMode || samples == 0 ||
        (mode == CullMode::Gpu && samples <= FRAME_OVERLAP)) {
        state.statsSnapshot.reset();
        return nullptr;
    }
    if (state.statsSnapshot && state.statsSnapshot->mode == mode && now < state.statsSnapshot->nextRefresh)
        return &*state.statsSnapshot;

    auto& snapshot = state.statsSnapshot.emplace();
    snapshot.mode = mode;
    snapshot.nextRefresh = now + std::chrono::milliseconds(250);
    snapshot.counters = engine.stats;
    if (engine.gpuProfiler.supported()) {
        snapshot.gpuTotalMs = engine.gpuProfiler.totalMs();
        for (size_t i = 0; i < static_cast<size_t>(GpuPass::CullDispatch); ++i)
            snapshot.gpuPassMs[i] = engine.gpuProfiler.passMs(static_cast<GpuPass>(i));
        if (mode == CullMode::Gpu)
            snapshot.cullDispatchMs = engine.gpuProfiler.cullDispatchMs();
    }
    return &snapshot;
}

void drawStatsTimings(const StatsSnapshot& snapshot, bool gpuTimestampsSupported)
{
    const auto& counters = snapshot.counters;
    ImGui::Text("frametime %.1f ms", counters.frametime);
    ImGui::Text("geometry record (CPU) %.3f ms (avg %.3f, max %.3f over %u frames)",
        counters.geometryRecordTime, counters.geometryRecordTimeAvg,
        counters.geometryRecordTimeMax, counters.geometryRecordSamples);
    if (!gpuTimestampsSupported) {
        ImGui::Text("GPU timestamps not supported");
        return;
    }
    ImGui::SeparatorText("GPU (ms)");
    ImGui::Text("total %.2f", snapshot.gpuTotalMs);
    for (size_t i = 0; i < static_cast<size_t>(GpuPass::CullDispatch); ++i) {
        const auto pass = static_cast<GpuPass>(i);
        ImGui::Text("%s %.3f", GpuProfiler::passName(pass), snapshot.gpuPassMs[i]);
        if (pass == GpuPass::Geometry && snapshot.cullDispatchMs) {
            ImGui::Indent();
            ImGui::Text("Early cull dispatch %.3f", *snapshot.cullDispatchMs);
            ImGui::Unindent();
        }
    }
}

void drawStats(VulkanEngine& engine)
{
    if (!state.statsOpen) return;
    if (ImGui::Begin("Stats", &state.statsOpen, ImGuiWindowFlags_NoFocusOnAppearing)) {
        const auto* snapshot = refreshStats(engine, std::chrono::steady_clock::now());
        if (snapshot)
            drawStatsTimings(*snapshot, engine.gpuProfiler.supported());
        else
            ImGui::TextDisabled("Waiting for frame stats...");
        const char* names[] = {"FIFO (vsync)", "MAILBOX", "IMMEDIATE"};
        const VkPresentModeKHR modes[] = {VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR};
        int current = 0;
        for (int i = 0; i < 3; ++i) if (modes[i] == engine.presentMode) current = i;
        if (ImGui::Combo("Present mode", &current, names, 3)) {
            engine.presentMode = modes[current];
            engine.resizeRequested = true;
        }
        if (snapshot) {
            const auto& counters = snapshot->counters;
            ImGui::Text("triangles %i", counters.triangleCount);
            ImGui::Text("draws %i", counters.drawcallCount);
            ImGui::Text("draw API calls %u", counters.apiDrawCalls);
            ImGui::Text("culled surfaces %u / %u", counters.culledSurfaces, counters.candidateSurfaces);
            if (snapshot->mode == CullMode::Gpu)
            {
                ImGui::Text("late-pass surfaces %u", counters.lateSurfaces);
                ImGui::Text("occluded surfaces %u", counters.occludedSurfaces);
            }
        }
    }
    ImGui::End();
}

void drawPostProcessing(VulkanEngine& engine)
{
    if (!state.postProcessingOpen) return;
    // Existing layouts already have a dock for Files but no saved position for this panel.
    if (const ImGuiWindow* files = ImGui::FindWindowByName("Files / Inspector"); files && files->DockId)
        ImGui::SetNextWindowDockID(files->DockId, ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Post-processing", &state.postProcessingOpen, ImGuiWindowFlags_NoFocusOnAppearing)) {
        ImGui::SeparatorText("Tone mapping");
        ImGui::DragFloat("Exposure", &engine.post.exposure, 0.01f, 0.01f, 32.f, "%.2f", ImGuiSliderFlags_Logarithmic);
        int tonemapOperator = static_cast<int>(engine.post.tonemapOperator);
        if (ImGui::Combo("Operator", &tonemapOperator, "ACES\0Khronos Neutral\0Reinhard\0")) {
            engine.post.tonemapOperator = static_cast<uint32_t>(tonemapOperator);
        }
        ImGui::SeparatorText("Bloom");
        ImGui::Checkbox("Enabled##bloom", &engine.post.bloom.enabled);
        ImGui::DragFloat("Intensity##bloom", &engine.post.bloom.intensity, 0.005f, 0.f, 4.f, "%.3f");
        ImGui::DragFloat("Threshold", &engine.post.bloom.threshold, 0.01f, 0.f, 16.f, "%.2f");
    }
    ImGui::End();
}

void drawLights(VulkanEngine& engine)
{
    if (!state.lightsOpen) return;
    if (ImGui::Begin("Lights", &state.lightsOpen, ImGuiWindowFlags_NoFocusOnAppearing)) {
        ImGui::SeparatorText("Sun");
        ImGui::Checkbox("Editor sun", &engine.lighting.sunEnabled);
        ImGui::SliderFloat4("Sunlight Color", &engine.sceneData.sunlightColor.x, 0.0f, 1.0f);
        ImGui::SliderFloat4("Sunlight Direction", &engine.sceneData.sunlightDirection.x, -1.0f, 1.0f);
        ImGui::SeparatorText("Sun shadows");
        ImGui::Checkbox("Enabled##sunShadows", &engine.shadows.enabled);
        ImGui::DragFloat("Distance", &engine.shadows.distance, 10.f, 10.f, 1e6f, "%.0f", ImGuiSliderFlags_Logarithmic);
        ImGui::SliderFloat("Normal bias (texels)", &engine.shadows.normalBiasTexels, 0.f, 8.f);
        ImGui::SliderFloat("Depth bias (texels)", &engine.shadows.depthBiasTexels, 0.f, 8.f);
        ImGui::SeparatorText("Lights");
        ImGui::CheckboxFlags("Cluster shading", &engine.sceneData.clusterShading, 1);
        ImGui::Combo("Cluster view", &engine.sceneData.clusterDebugView, "Off\0Tiles (x, y)\0Depth slices (z)\0Lights per cluster\0");
        ImGui::DragFloat("Directional scale", &engine.lighting.directionalScale, 0.0001f, 0.f, 100.f, "%.5f",
            ImGuiSliderFlags_Logarithmic);
        ImGui::DragFloat("Point/spot scale", &engine.lighting.punctualScale, 0.00001f, 0.f, 100.f, "%.6f",
            ImGuiSliderFlags_Logarithmic);
        ImGui::Checkbox("Emissive lights", &engine.lighting.emissiveLights);
        ImGui::DragFloat("Emissive scale", &engine.lighting.emissiveScale, 1.f, 0.f, 1e6f, "%.1f", ImGuiSliderFlags_Logarithmic);
        ImGui::Text("Uploaded %u of %u enabled (max %d)", engine.sceneData.lightCount, engine.stats.enabledLights, MAX_SCENE_LIGHTS);

        const auto drawLight = [](SceneLight& light, size_t index) {
            const char* typeName = light.type == LightType::Directional ? "Directional"
                : light.type == LightType::Point ? "Point" : "Spot";
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::TreeNode("light", "%s [%s]", light.name.c_str(), typeName)) {
                ImGui::Checkbox("Enabled", &light.enabled);
                ImGui::ColorEdit3("Color", &light.color.x);
                ImGui::DragFloat("Intensity", &light.intensity, 1.f, 0.f, 1e6f);
                if (light.type != LightType::Directional) {
                    ImGui::DragFloat("Range (m)", &light.range, 0.1f, 0.01f, 1000.f);
                }
                if (light.type == LightType::Spot) {
                    ImGui::SliderAngle("Inner cone", &light.innerConeAngle, 0.f, 90.f);
                    ImGui::SliderAngle("Outer cone", &light.outerConeAngle, 0.f, 90.f);
                    light.innerConeAngle = std::min(light.innerConeAngle, light.outerConeAngle);
                }
                if (light.type != LightType::Directional)
                    ImGui::Text("Position %.1f %.1f %.1f", light.position.x, light.position.y, light.position.z);
                if (light.type != LightType::Point) {
                    // Edited as pitch (negative points down) and yaw around +Y, so the direction stays normalized.
                    const glm::vec3 direction = glm::normalize(light.direction);
                    float pitch = std::asin(std::clamp(direction.y, -1.f, 1.f));
                    float yaw = std::atan2(direction.z, direction.x);
                    const bool pitchChanged = ImGui::SliderAngle("Pitch", &pitch, -90.f, 90.f);
                    const bool yawChanged = ImGui::SliderAngle("Yaw", &yaw, -180.f, 180.f);
                    if (pitchChanged || yawChanged) {
                        light.direction = glm::vec3(std::cos(pitch) * std::cos(yaw), std::sin(pitch), std::cos(pitch) * std::sin(yaw));
                    }
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        };

        bool any = false;
        for (const auto& file : state.files) {
            const auto scene = file.scene.lock();
            if (!scene || scene->lights.empty()) continue;
            any = true;
            ImGui::PushID(file.path.c_str());
            const std::string fileName = std::filesystem::path(file.path).filename().string();
            if (ImGui::TreeNodeEx("file", ImGuiTreeNodeFlags_DefaultOpen, "%s (%zu)", fileName.c_str(), scene->lights.size())) {
                size_t emissiveCount = 0;
                for (size_t i = 0; i < scene->lights.size(); i++) {
                    if (scene->lights[i].emissive) {
                        emissiveCount++;
                        continue;
                    }
                    drawLight(scene->lights[i], i);
                }
                if (emissiveCount > 0 && ImGui::TreeNode("emissive", "Emissive lights (%zu)", emissiveCount)) {
                    for (size_t i = 0; i < scene->lights.size(); i++) {
                        if (scene->lights[i].emissive) drawLight(scene->lights[i], i);
                    }
                    ImGui::TreePop();
                }
                ImGui::TreePop();
            }
            ImGui::PopID();
        }
        if (!any) ImGui::TextDisabled("No lights in loaded files.");
    }
    ImGui::End();
}
// Selects the mesh node under the mouse, or clears the selection when the ray hits nothing.
void pickNodeAtMouse(VulkanEngine& engine, const glm::mat4& view, const ImGuiViewport& viewport)
{
    const GpuScene* scene = engine.pickableScene();
    if (!scene) return;
    const ImVec2 mouse = ImGui::GetMousePos();
    const Editor::Ray ray = Editor::viewportRay({ mouse.x, mouse.y }, { viewport.Pos.x, viewport.Pos.y },
        { viewport.Size.x, viewport.Size.y }, view, engine.sceneData.proj);
    const Node* hit = Editor::pickNode(*scene, ray);
    if (!hit) {
        state.selectedNode.reset();
        return;
    }
    for (const auto& [path, loaded] : engine.loadedScenes) {
        for (const auto& [name, node] : loaded->nodes) {
            if (node.get() == hit) {
                state.selectedFile = path;
                state.selectedNode = node;
                return;
            }
        }
    }
}

// Outlines the node's oriented box on the ImGui background list, below panes and above the rendered scene.
void drawSelectionOutline(const Node& node, const Editor::LocalBox& box, const glm::mat4& view,
    const glm::mat4& projection, const ImGuiViewport& viewport, ImVec2 clipPosition, ImVec2 clipSize)
{
    const glm::mat4 toClip = projection * view * node.worldTransform;
    ImVec2 points[8];
    bool visible[8];
    for (int i = 0; i < 8; i++) {
        const glm::vec3 corner = box.center + box.halfExtents
            * glm::vec3((i & 1) ? 1.f : -1.f, (i & 2) ? 1.f : -1.f, (i & 4) ? 1.f : -1.f);
        const glm::vec4 clip = toClip * glm::vec4(corner, 1.f);
        visible[i] = clip.w > 1e-4f;
        points[i] = ImVec2(viewport.Pos.x + (clip.x / clip.w * 0.5f + 0.5f) * viewport.Size.x,
            viewport.Pos.y + (clip.y / clip.w * 0.5f + 0.5f) * viewport.Size.y);
    }
    ImDrawList* drawList = ImGui::GetBackgroundDrawList(const_cast<ImGuiViewport*>(&viewport));
    drawList->PushClipRect(clipPosition, ImVec2(clipPosition.x + clipSize.x, clipPosition.y + clipSize.y), true);
    for (int i = 0; i < 8; i++) {
        for (int bit : { 1, 2, 4 }) {
            // Edges with a corner behind the camera are skipped rather than clipped.
            if ((i & bit) || !visible[i] || !visible[i | bit]) continue;
            drawList->AddLine(points[i], points[i | bit], IM_COL32(255, 170, 40, 255), 1.5f);
        }
    }
    drawList->PopClipRect();
}

// Ctrl+W/E/R pick translate/rotate/scale and Ctrl+Q toggles local axes (plain WASD flies the camera). Ignored while
// typing, while an item is active, during a gizmo drag, or with Alt/Super held.
void handleGizmoShortcuts()
{
    const ImGuiIO& io = ImGui::GetIO();
    if (!io.KeyCtrl || io.WantTextInput || ImGui::IsAnyItemActive() || state.transformGizmo.isUsing()
        || io.KeyAlt || io.KeySuper) {
        return;
    }
    auto& gizmo = state.transformGizmo;
    if (ImGui::IsKeyPressed(ImGuiKey_W, false)) gizmo.operation = Editor::TransformOperation::Translate;
    if (ImGui::IsKeyPressed(ImGuiKey_E, false)) gizmo.operation = Editor::TransformOperation::Rotate;
    if (ImGui::IsKeyPressed(ImGuiKey_R, false)) gizmo.operation = Editor::TransformOperation::Scale;
    if (ImGui::IsKeyPressed(ImGuiKey_Q, false)) gizmo.localSpace = !gizmo.localSpace;
}

// Mode buttons in the viewport's top-left corner.
void drawGizmoToolbar(ImVec2 clipPosition)
{
    constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove
        | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing
        | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoDocking;
    ImGui::SetNextWindowPos(ImVec2(clipPosition.x + 12.f, clipPosition.y + 12.f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    if (ImGui::Begin("##GizmoToolbar", nullptr, flags)) {
        auto& gizmo = state.transformGizmo;
        const auto modeButton = [&](const char* label, Editor::TransformOperation operation) {
            const bool active = gizmo.operation == operation;
            if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if (ImGui::Button(label)) gizmo.operation = operation;
            if (active) ImGui::PopStyleColor();
            ImGui::SameLine();
        };
        modeButton("Move (Ctrl+W)", Editor::TransformOperation::Translate);
        modeButton("Rotate (Ctrl+E)", Editor::TransformOperation::Rotate);
        modeButton("Scale (Ctrl+R)", Editor::TransformOperation::Scale);
        ImGui::BeginDisabled(gizmo.operation == Editor::TransformOperation::Scale);
        ImGui::Checkbox("Local (Ctrl+Q)", &gizmo.localSpace);
        ImGui::EndDisabled();
        if (gizmo.operation == Editor::TransformOperation::Scale && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Scaling always uses local axes.");
    }
    ImGui::End();
}

} // namespace

void Editor::handleUi(VulkanEngine* engine, Camera& camera)
{
    if (!state.pendingSelection.empty()) {
        if (engine->loadedScenes.contains(state.pendingSelection)) {
            state.selectedFile = state.pendingSelection;
            state.selectedNode.reset();
            state.pendingSelection.clear();
        } else if (!engine->assetStreamer.isLoading(state.pendingSelection)) {
            state.pendingSelection.clear();
        }
    }
    if (ImGui::BeginMainMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            if (ImGui::MenuItem("Load")) {
                if (auto path = openFileDialog()) {
                    const auto source = std::filesystem::absolute(*path).lexically_normal().string();
                    if (engine->assetStreamer.requestLoad(source)) state.pendingSelection = source;
                }
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View")) {
            ImGui::MenuItem("Scene", nullptr, &state.sceneOpen);
            ImGui::MenuItem("Files / Inspector", nullptr, &state.filesOpen);
            ImGui::MenuItem("Stats", nullptr, &state.statsOpen);
            ImGui::MenuItem("Post-processing", nullptr, &state.postProcessingOpen);
            ImGui::MenuItem("Lights", nullptr, &state.lightsOpen);
            ImGui::Separator();
            ImGui::MenuItem("Grid", nullptr, &engine->editorGuides.showGrid);
            ImGui::MenuItem("Axes", nullptr, &engine->editorGuides.showAxes);
            ImGui::SeparatorText("Culling");
            if (ImGui::MenuItem("None", nullptr, engine->cullMode == CullMode::None)) engine->cullMode = CullMode::None;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Draw every candidate surface, for comparing rendering and draw counts without culling.");
            if (ImGui::MenuItem("CPU frustum", nullptr, engine->cullMode == CullMode::Cpu)) engine->cullMode = CullMode::Cpu;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("The CPU tests each surface's world bounds and draws visible surfaces one call each.");
            if (ImGui::MenuItem("GPU frustum", nullptr, engine->cullMode == CullMode::Gpu)) engine->cullMode = CullMode::Gpu;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("A compute shader decides visibility; opaque surfaces are compacted and drawn with indirect count.\nStats show the shader's counts of visible draws and triangles, read back two frames late.");
            if (ImGui::MenuItem("Occlusion culling", nullptr, engine->occlusionCulling, engine->cullMode == CullMode::Gpu))
                engine->occlusionCulling = !engine->occlusionCulling;
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("GPU culling only: also skip surfaces hidden behind the depth pyramid.");
            ImGui::Separator();
            if (ImGui::MenuItem("Reset Layout")) state.resetLayout = true;
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Camera")) {
            ImGui::TextDisabled("WASD movement speed");
            ImGui::SetNextItemWidth(220.f);
            ImGui::SliderFloat("Move speed", &camera.movementSpeed, 0.1f, 1000.f,
                "%.1f units/s", ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("Ctrl+click to enter a speed (up to 1000). Raise it for large models.");
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Gizmo")) {
            auto& gizmo = state.transformGizmo;
            if (ImGui::MenuItem("Translate", nullptr, gizmo.operation == Editor::TransformOperation::Translate))
                gizmo.operation = Editor::TransformOperation::Translate;
            if (ImGui::MenuItem("Rotate", nullptr, gizmo.operation == Editor::TransformOperation::Rotate))
                gizmo.operation = Editor::TransformOperation::Rotate;
            if (ImGui::MenuItem("Scale", nullptr, gizmo.operation == Editor::TransformOperation::Scale))
                gizmo.operation = Editor::TransformOperation::Scale;
            ImGui::Separator();
            ImGui::MenuItem("Local axes", nullptr, &gizmo.localSpace);
            ImGui::TextDisabled("Scaling always uses local axes.");
            ImGui::EndMenu();
        }
        for (const AssetLoadStatus& load : engine->assetStreamer.status()) {
            ImGui::Separator();
            if (load.importing) {
                ImGui::TextDisabled("Loading %s: importing", load.fileName.c_str());
            } else {
                ImGui::TextDisabled("Loading %s: textures %u/%u", load.fileName.c_str(), load.texturesDone, load.texturesTotal);
            }
        }
        ImGui::EndMainMenuBar();
    }
    const ImGuiID dockspaceId = drawDockspace();
    syncFiles(*engine);
    drawScene();
    drawFiles();
    drawStats(*engine);
    drawPostProcessing(*engine);
    drawLights(*engine);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const ImGuiDockNode* center = ImGui::DockBuilderGetCentralNode(dockspaceId);
    const ImVec2 clipPosition = center ? center->Pos : viewport->WorkPos;
    const ImVec2 clipSize = center ? center->Size : viewport->WorkSize;
    handleGizmoShortcuts();
    drawGizmoToolbar(clipPosition);
    // Pick on a left click that neither started nor ended on UI or a gizmo, and did not drag.
    const ImGuiIO& io = ImGui::GetIO();
    const ImVec2 clipEnd(clipPosition.x + clipSize.x, clipPosition.y + clipSize.y);
    const bool pointerFree = ImGui::IsMouseHoveringRect(clipPosition, clipEnd, false)
        && !io.WantCaptureMouse && !Editor::capturesPointer();
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        state.pickPressValid = pointerFree;
    }
    if (ImGui::IsMouseReleased(ImGuiMouseButton_Left) && state.pickPressValid) {
        state.pickPressValid = false;
        const ImVec2 drag = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.f);
        if (pointerFree && drag.x * drag.x + drag.y * drag.y < 9.f) {
            pickNodeAtMouse(*engine, camera.getViewMatrix(), *viewport);
        }
    }

    const auto selected = state.selectedNode.lock();
    const auto selectedBox = selected ? Editor::nodeLocalBox(*selected) : std::nullopt;
    // Handles and the orientation pivot sit at the center of the object's box, not at its node origin.
    const glm::vec3 localPivot = selectedBox ? selectedBox->center : glm::vec3(0.f);
    const glm::vec3 pivot = selected ? glm::vec3(selected->worldTransform * glm::vec4(localPivot, 1.f)) : glm::vec3(0.f);
    Editor::drawOrientationWidget(camera, clipPosition, clipSize, pivot,
        !state.transformGizmo.isUsing());

    if (selected && selectedBox) {
        drawSelectionOutline(*selected, *selectedBox, camera.getViewMatrix(), engine->sceneData.proj, *viewport,
            clipPosition, clipSize);
    }

    // Undo Vulkan's Y flip and reversed depth for ImGuizmo's screen convention.
    glm::mat4 gizmoProjection = engine->sceneData.proj;
    gizmoProjection[1][1] *= -1.f;
    for (int column = 0; column < 4; ++column)
        gizmoProjection[column][2] = gizmoProjection[column][3] - gizmoProjection[column][2];
    if (state.transformGizmo.draw(selected.get(), localPivot, camera.getViewMatrix(), gizmoProjection,
            viewport->Pos, viewport->Size, clipPosition, clipSize,
            !Editor::orientationWidgetCapturesMouse()))
        engine->markTransformsDirty(*selected);
    state.focusPrimaryPanes = false;
}

bool Editor::capturesPointer()
{
    return state.transformGizmo.capturesMouse() || orientationWidgetCapturesMouse();
}

void Editor::setupTheme()
{
     ImGuiStyle& style  = ImGui::GetStyle();
    ImVec4*     colors = style.Colors;

    // Corners
    style.WindowRounding    = 8.0f;
    style.ChildRounding     = 8.0f;
    style.FrameRounding     = 6.0f;
    style.PopupRounding     = 6.0f;
    style.ScrollbarRounding = 6.0f;
    style.GrabRounding      = 6.0f;
    style.TabRounding       = 6.0f;

    // Colors
    colors[ImGuiCol_Text]                  = ImVec4(0.90f, 0.90f, 0.90f, 1.00f);
    colors[ImGuiCol_TextDisabled]          = ImVec4(0.50f, 0.50f, 0.50f, 1.00f);
    colors[ImGuiCol_WindowBg]              = ImVec4(0.10f, 0.10f, 0.10f, 1.00f);
    colors[ImGuiCol_ChildBg]               = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
    colors[ImGuiCol_PopupBg]               = ImVec4(0.08f, 0.08f, 0.08f, 0.94f);
    colors[ImGuiCol_Border]                = ImVec4(0.25f, 0.25f, 0.25f, 0.70f);
    colors[ImGuiCol_BorderShadow]          = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    colors[ImGuiCol_FrameBg]               = ImVec4(0.18f, 0.18f, 0.18f, 1.00f);
    colors[ImGuiCol_FrameBgHovered]        = ImVec4(0.25f, 0.25f, 0.25f, 1.00f);
    colors[ImGuiCol_FrameBgActive]         = ImVec4(0.30f, 0.30f, 0.30f, 1.00f);
    colors[ImGuiCol_TitleBg]               = ImVec4(0.10f, 0.10f, 0.10f, 1.00f);
    colors[ImGuiCol_TitleBgActive]         = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);
    colors[ImGuiCol_TitleBgCollapsed]      = ImVec4(0.08f, 0.08f, 0.08f, 1.00f);
    colors[ImGuiCol_MenuBarBg]             = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
    colors[ImGuiCol_ScrollbarBg]           = ImVec4(0.02f, 0.02f, 0.02f, 0.53f);
    colors[ImGuiCol_ScrollbarGrab]         = ImVec4(0.30f, 0.30f, 0.30f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabHovered]  = ImVec4(0.35f, 0.35f, 0.35f, 1.00f);
    colors[ImGuiCol_ScrollbarGrabActive]   = ImVec4(0.40f, 0.40f, 0.40f, 1.00f);
    colors[ImGuiCol_CheckMark]             = ImVec4(0.80f, 0.80f, 0.80f, 1.00f);
    colors[ImGuiCol_SliderGrab]            = ImVec4(0.70f, 0.70f, 0.70f, 1.00f);
    colors[ImGuiCol_SliderGrabActive]      = ImVec4(0.85f, 0.85f, 0.85f, 1.00f);
    colors[ImGuiCol_Button]                = ImVec4(0.20f, 0.20f, 0.20f, 1.00f);
    colors[ImGuiCol_ButtonHovered]         = ImVec4(0.30f, 0.30f, 0.30f, 1.00f);
    colors[ImGuiCol_ButtonActive]          = ImVec4(0.35f, 0.35f, 0.35f, 1.00f);
    colors[ImGuiCol_Header]                = ImVec4(0.25f, 0.25f, 0.25f, 0.55f);
    colors[ImGuiCol_HeaderHovered]         = ImVec4(0.35f, 0.35f, 0.35f, 0.80f);
    colors[ImGuiCol_HeaderActive]          = ImVec4(0.40f, 0.40f, 0.40f, 1.00f);
    colors[ImGuiCol_Separator]             = ImVec4(0.30f, 0.30f, 0.30f, 0.50f);
    colors[ImGuiCol_SeparatorHovered]      = ImVec4(0.45f, 0.45f, 0.45f, 0.78f);
    colors[ImGuiCol_SeparatorActive]       = ImVec4(0.50f, 0.50f, 0.50f, 1.00f);
    colors[ImGuiCol_ResizeGrip]            = ImVec4(0.30f, 0.30f, 0.30f, 0.25f);
    colors[ImGuiCol_ResizeGripHovered]     = ImVec4(0.45f, 0.45f, 0.45f, 0.67f);
    colors[ImGuiCol_ResizeGripActive]      = ImVec4(0.50f, 0.50f, 0.50f, 0.95f);
    colors[ImGuiCol_Tab]                   = ImVec4(0.12f, 0.12f, 0.12f, 1.00f);
    colors[ImGuiCol_TabHovered]            = ImVec4(0.30f, 0.30f, 0.30f, 0.80f);
    colors[ImGuiCol_TabActive]             = ImVec4(0.25f, 0.25f, 0.25f, 1.00f);
    colors[ImGuiCol_TabUnfocused]          = ImVec4(0.10f, 0.10f, 0.10f, 0.97f);
    colors[ImGuiCol_TabUnfocusedActive]    = ImVec4(0.18f, 0.18f, 0.18f, 1.00f);
    //colors[ImGuiCol_DockingPreview]        = ImVec4(0.30f, 0.30f, 0.30f, 0.70f);
    //colors[ImGuiCol_DockingEmptyBg]        = ImVec4(0.15f, 0.15f, 0.15f, 1.00f);
    colors[ImGuiCol_PlotLines]             = ImVec4(0.70f, 0.70f, 0.70f, 1.00f);
    colors[ImGuiCol_PlotLinesHovered]      = ImVec4(0.90f, 0.50f, 0.50f, 1.00f);
    colors[ImGuiCol_PlotHistogram]         = ImVec4(0.80f, 0.65f, 0.00f, 1.00f);
    colors[ImGuiCol_PlotHistogramHovered]  = ImVec4(0.90f, 0.50f, 0.00f, 1.00f);
    colors[ImGuiCol_TextSelectedBg]        = ImVec4(0.30f, 0.30f, 0.30f, 0.35f);
    colors[ImGuiCol_DragDropTarget]        = ImVec4(1.00f, 0.00f, 0.00f, 0.90f);
    colors[ImGuiCol_NavHighlight]          = ImVec4(0.70f, 0.70f, 0.70f, 1.00f);
    colors[ImGuiCol_NavWindowingHighlight] = ImVec4(1.00f, 1.00f, 1.00f, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg]     = ImVec4(0.80f, 0.80f, 0.80f, 0.20f);
    colors[ImGuiCol_ModalWindowDimBg]      = ImVec4(0.80f, 0.80f, 0.80f, 0.35f);
}
