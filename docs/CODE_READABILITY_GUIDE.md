# Reading and refactoring vk-playground

**Start with the edits that require the reader to remember a second step.** For example, changing the present mode also requires requesting a resize. Changing a node also requires refreshing its children and notifying the GPU scene. A good interface lets the caller express one intent and makes the owner responsible for all its consequences.

The best model is already here: read [`VulkanEngine::draw`](../src/vk_engine.cpp#L528). In about two dozen lines you can see when the frame stops, when the object table changes, and which pass runs next. Keep that outline. The goal is to make the rest of the code as easy to trace, not to hit a line limit.

This is a static review of the application, renderer, shared helpers, import paths, shaders, exercises and build rules. Links refer to the reviewed checkout; use the symbol names if lines move. `clangd` was unavailable on PATH, so caller observations come from source inspection and text search, not a complete semantic index. No build, runtime, visual or Vulkan validation checks were run. Examples are proposed C++20 designs, not applied patches. Checks below are exercises for future changes.

## What to do first

| Order | Change | What you learn | Risk |
|---|---|---|---|
| 1 | Give present-mode changes one owner; distinguish the app loop from a frame | Choose an interface by reading its caller | Small, behavior-preserving |
| 2 | Protect scene membership and group transform edits | Make related writes inseparable | Medium, preserve ownership and timing |
| 3 | Trace when shadows read bounds | Find a dependency hidden by function names | Potential behavior fix; isolate it |
| 4 | Separate load requests, publication and completion | Model time and identity in asynchronous code | Medium; decide reload policy first |
| 5 | Replace parallel texture lists and manual pixel ownership | Use types to rule out mistakes | Local first; keep color policy separate |
| 6 | Clarify input, picking and statistics | Separate decisions from UI work | Small pieces, one at a time |
| 7 | Improve draw data, resource lifetimes and build rules | Group by use and lifetime, not by file size | Defer changes that need GPU verification |

**If you only have one study session:** do §1, then try to predict what happens on the first frame after loading a model before reading §3. For an independent exercise without a GPU, use §10.

## 1. Write the caller you want to read

[The Stats panel](../src/app/ui.cpp#L349) currently knows both what the user picked and how the renderer applies it:

```cpp
engine.presentMode = modes[current];
engine.resizeRequested = true;
```

Imagine adding a keyboard shortcut. Would you remember the second line? Put the rule at the only place that needs to know how a mode takes effect:

```cpp
// In VulkanEngine. Keep the selected mode private.
VkPresentModeKHR presentMode() const { return presentMode_; }

void requestPresentMode(VkPresentModeKHR mode) {
    presentMode_ = mode;
    resizeRequested = true;
}

// In the panel.
if (ImGui::Combo("Present mode", &current, names, 3))
    engine.requestPresentMode(modes[current]);
```

Update the combo's current-value lookup too. Keep the device support check and FIFO fallback in [`createSwapchain`](../src/vk_engine.cpp#L1004). A request is not proof that the mode is active. Do not rebuild the swapchain inside ImGui. SDL resize events still need their own way to request recreation.

**Why not a setter for everything?** [The exposure slider](../src/app/ui.cpp#L375) changes a plain setting. It need not know about a second operation. Passing `PostSettings&` to `drawPostProcessing` instead of the whole engine communicates enough. A setter that only copies a float adds little.

**Next small edit:** [`Application::run`](../src/app/application.cpp#L27) loops; [`VulkanEngine::run`](../src/vk_engine.cpp#L811) tries one frame and can return before drawing. Keep `app.run()` and call `engine.renderFrame(mainCamera)` at [the loop boundary](../src/app/application.cpp#L80). Consider `recordAndSubmitFrame` for the inner `draw`, not another `run` synonym. Preserve projection before UI and camera view after UI: the widgets need one and can change the other.

Compare [Application's flags](../src/app/application.h#L14) with [the engine's flags](../src/vk_engine.h#L267) and [the actual event writes](../src/app/application.cpp#L45). The loop uses `Application::freezeRendering` and `engine.resizeRequested`. The opposite pair appears unused. Confirm references before removing those fields. A reader should not have to guess which copy matters.

**Check:** change present mode, resize, minimize and restore. A deferred resize must stay pending. A naming-only change should not change timing, event handling or frame order.

## 2. Protect the rules that keep several views of a scene in sync

### Scene membership is more than a map

Follow a successful import through [publication](../src/asset_streamer.cpp#L436), [`setScene`](../src/vk_engine.cpp#L579), [picking](../src/vk_engine.h#L257) and [rebuild and slot binding](../src/vk_engine.cpp#L535). Three numbers answer **different questions**:

| Value | What it describes | Who advances it |
|---|---|---|
| `sceneStructureVersion` | Which scenes the engine owns | `setScene`, even for same-path replacement |
| `gpuSceneVersion` | Which membership the object table represents | `rebuildGpuScene` |
| `slotSceneVersion[slot]` | Which table that frame slot's descriptors refer to | `syncGpuSceneSlot` after the slot is safe to reuse |

The map is public but the versions are private. A future `loadedScenes[path] = scene` can bypass the version change. That matters because [objects borrow node pointers](../src/gpu_scene.h#L23). The existing `pickableScene()` guard only helps if every replacement changes the version. This is an interface risk, not a claim that the current import path bypasses `setScene`.

**Smallest edit:** make the map private, reuse the existing `GpuScene::SceneMap` type or move the alias beside `LoadedScene`, and return a const reference for readers. Keep `setScene` as the sole live membership writer. Keep shutdown's clear in shutdown. A const map of `shared_ptr`s protects membership, not the pointed-to nodes.

**Then simplify the editor.** [`syncFiles`](../src/app/ui.cpp#L84) checks size, looks up every path and locks weak references to detect replacements. Once all writes pass through one operation, let the editor remember the last membership revision it processed. Compare that number before rebuilding labels and node names. Use the membership revision, **not** the GPU revision: UI runs before GPU rebuild. Initialize the cache as unseen and reset it when its engine changes. Keep the weak references, sort order and current selection-reset policy. Don't copy the map on every frame.

### Transform edits are not membership changes

[The gizmo](../src/app/transform_gizmo.cpp#L126) computes a local matrix, writes it and refreshes the subtree. [The caller](../src/app/ui.cpp#L696) then marks the subtree dirty. A future numeric inspector or undo action could easily do only half the work.

Let the gizmo propose `std::optional<glm::mat4>`; no edit gives `std::nullopt`. Keep pivot removal, inverse-parent math, finite checks and input capture in the adapter. Give all edit sources one commit operation:

```cpp
void VulkanEngine::applyLocalTransform(Node& node, const glm::mat4& local) {
    const auto parent = node.parent.lock();
    node.localTransform = local;
    node.refreshTransform(parent ? parent->worldTransform : glm::mat4(1.f));
    markTransformsDirty(node);
}
```

This sketch assumes a live node and a validated local matrix. If the parent was already resolved for the edit, reuse that result within the same call. Keep [the stale-table guard](../src/vk_engine.cpp#L571): a pending full rebuild includes the new transform. Do not force a full rebuild on every drag. In [`Node::refreshTransform`](../src/scene.h#L67), `for (const auto& child : children)` also avoids copying a `shared_ptr` for each visit.

**Check:** move a parent with a rotated/scaled child, try a singular parent, then replace the same file. Preserve shear, child placement and selection cleanup. Test a real hierarchy: [the streaming path](../src/asset_streamer.cpp#L395) makes top-level nodes from baked world transforms, so a typical File → Load example may not exercise parent propagation.

## 3. Worked investigation: which frame owns the shadow bounds?

**Source finding, not a reproduced visual bug.** Read this sequence in execution order rather than file order:

1. [`run`](../src/vk_engine.cpp#L824) publishes imports, handles gizmos, then calls `updateScene` before `draw`.
2. [`updateScene`](../src/vk_engine.cpp#L837) calls [`updateShadowCascades`](../src/vk_engine.cpp#L736). [`ShadowPass::update`](../src/shadow_pass.cpp#L69) tests `scene.empty()` and fits the shadow volume using cached `worldBounds`.
3. Only later does [`draw`](../src/vk_engine.cpp#L528) rebuild a changed scene. [`uploadSceneData`](../src/vk_engine.cpp#L706) copies the shadow uniforms **before** calling `flushDirty`, which [refreshes edited bounds](../src/gpu_scene.cpp#L211).
4. [Shadow recording](../src/shadow_pass.cpp#L132) now uses the earlier `active_` and cascade matrices with the refreshed objects.

**Prediction:** on the first successful draw after publishing the first nonempty scene, the earlier empty table can disable shadows for that frame. On a transform edit the fit can use the previous bounds. That does not establish visible clipping or flicker. A static screenshot several frames later cannot settle the question.

**Design the order from the data dependency.** A possible outline inside `draw`, after successful acquire and command-buffer begin:

```cpp
assetStreamer.recordUploads(cmd);
if (gpuSceneVersion != sceneStructureVersion) rebuildGpuScene(cmd);
syncGpuSceneSlot(getCurrentFrameSlot());
gpuScene.flushDirty(cmd, getCurrentFrameSlot());  // refresh CPU bounds and record copies
updateShadowCascades();                          // now reads those bounds
writeSceneUniformsAndLights();                   // host writes and flushes only
recordShadowPass(cmd);
```

This replaces the old calls; don't perform either update twice. Leave view/frustum preparation and `gatherLights()` before cascade selection. Keep the current slot wait, upload barriers and rendering scopes explicit. A smaller alternative, if moving the copy recording is undesirable, is to separate CPU cache refresh from GPU copy recording, but that introduces a second phase to track. Prefer the first outline unless another caller needs the split.

**Discriminating check:** with a valid sun and shadows enabled, capture the scene revisions, object count, `active_` and one moved object's bounds at cascade fitting and shadow recording on the first import frame and during a large drag. Compare the same frame, not two settled frames. Inspect the image and validation output separately. Treat this as a behavior change in its own review.

## 4. Model loading: name the event, not just the file

### Draw the path before reorganizing the files

[File → Load](../src/app/ui.cpp#L584) → [`requestLoad`](../src/asset_streamer.cpp#L87) → [worker `runImport`](../src/asset_streamer.cpp#L142) → [`importModel`](../src/vk_loader.cpp#L585) → [Assimp `Model`](../src/model/model.cpp#L58) → [`onImported`](../src/asset_streamer.cpp#L293) → [record copies](../src/asset_streamer.cpp#L464) → [publish during `update`](../src/asset_streamer.cpp#L425).

The editor does not branch on `.gltf` here. [`loadGltf`](../src/vk_loader.cpp#L142) is a separate fastgltf route, not the implementation behind this menu. Put the Assimp conversion next to `SceneImport` and keep the synchronous fastgltf entry point clearly separate while deciding if it still has a supported caller. Do not delete it or silently reroute files on the strength of a text search. The routes need not produce the same hierarchy or materials.

### A path identifies a document, not an attempt to load it

[`pendingSelection`](../src/app/ui.cpp#L575) asks whether the map contains the requested path. Try this on paper: A and B are loaded, B is selected, and you reload A. The old A still satisfies `contains(A)` even if the worker has not finished. The editor can select A and clear B's node before success. [A parse failure](../src/asset_streamer.cpp#L299) removes the job without publishing a replacement.

Decide the policy first. If selection should follow **successful publication**, keep `{path, previousScene}` with a weak reference to the old scene. Select when the path exists and the current pointer differs from the old one. If the job ends without replacement, clear only the pending request. For a new file there is no previous scene. If multiple consumers need completion events, return the existing `jobId` and report publication/failure by ID instead. Don't build an event system for one panel. `!isLoading()` alone is insufficient: textures can still be streaming after publication.

**Check:** first load, failed reload, successful same-path reload, duplicate request while busy, and A then B finishing in reverse order. Decide whether the last accepted request wins; the single pending field currently tracks only one. Keep [the separate `syncFiles` reset](../src/app/ui.cpp#L96) in mind when testing selection.

### Replace dependent flags, not independent progress

[`LoadJob`](../src/asset_streamer.h#L55) has `importing`, `geometryRecorded` and `registered`. Write down the meaningful combinations before replacing them:

| Proposed phase | Enters when | Leaves when |
|---|---|---|
| `Importing` | Request accepted | Parse fails or scene data arrives |
| `RecordingGeometry` | Geometry needs copies | Final chunk is recorded |
| `ReadyToPublish` | No geometry or final chunk recorded | Main thread calls `setScene` |
| `Published` | Scene becomes visible to the engine | All texture results have been handled |

Textures can finish on either side of publication. Keep `texturesDone` and `texturesTotal` separate. A failed texture still [counts as handled](../src/asset_streamer.cpp#L538). Recorded does **not** mean GPU-complete; [timeline retirement](../src/asset_streamer.cpp#L455) owns staging release. Preserve [the oversized-item exception](../src/asset_streamer.cpp#L22) and the distinction between live staging bytes and per-frame copy bytes.

Split `onImported` along its outputs: material bindings and placeholder slots, mesh assets and placements, then job progress and decode scheduling. Keep the early failure return and the order visible. Pass references to the existing job/import; do not copy vertex arrays into helper arguments. The [short lock around queue exchange](../src/asset_streamer.cpp#L427) is a good pattern: release it before doing expensive work.

## 5. Replace conventions with types where they buy something

### A material binding is one fact

[`MaterialInfo`](../src/model/model.h#L43) pairs `textureIndices[t]` with `textureFileTypes[t]`. [The producer](../src/model/model.cpp#L213) appends to both lists; [the consumer](../src/vk_loader.cpp#L659) compares strings. The type system permits unequal lengths, misspellings and reordered entries.

```cpp
enum class MaterialChannel { Diffuse, Specular, Normal, Height, Occlusion,
                             Metallic, Roughness, Emissive };
struct TextureBinding {
    uint32_t textureIndex;
    MaterialChannel channel;
};
// MaterialInfo now holds one std::vector<TextureBinding>.
```

Translate Assimp types at the boundary. Preserve the existing mapping: `NORMALS` and `HEIGHT` both feed normal; `AMBIENT` currently produces `texture_height`, which the shown consumer does not bind. Make that ignore explicit. Preserve first-match priority and [the shared metallic/roughness special case](../src/vk_loader.cpp#L682). Do not merge this enum with `TextureRole`: metallic, roughness and occlusion are distinct channels that share a scalar decoding role.

**Separate policy question:** [path deduplication](../src/model/model.cpp#L281) and [request deduplication by texture index](../src/vk_loader.cpp#L635) mean the first role decides `srgb` and placeholder behavior. If one image serves as both color and linear data, later uses reuse that decision. Test such an asset before changing policy. Simply adding the role to the key is incomplete: the importer moves embedded bytes, and [the scene stores images by key](../src/asset_streamer.cpp#L531). Separate source-byte identity from decoded-view identity first.

### Pixel ownership should survive an early return

[The non-DDS decode path](../src/asset_streamer.cpp#L250) uses a mutable pointer, `fromStbi`, a `const_cast` and several conditional frees. The actual distinction is whether stb owns a newly allocated result or the request lends a read-only view.

```cpp
using StbiPixels = std::unique_ptr<unsigned char, decltype(&stbi_image_free)>;
StbiPixels decoded{nullptr, &stbi_image_free};
const unsigned char* pixels = nullptr;
if (!request.filePath.empty()) {
    decoded.reset(stbi_load(request.filePath.c_str(), &width, &height, &channels, 4));
    pixels = decoded.get();
} else if (!request.encoded.empty()) {
    decoded.reset(stbi_load_from_memory(request.encoded.data(),
        static_cast<int>(request.encoded.size()), &width, &height, &channels, 4));
    pixels = decoded.get();
} else if (!request.rgba.empty()) {
    pixels = request.rgba.data();
    width = static_cast<int>(request.rgbaWidth);
    height = static_cast<int>(request.rgbaHeight);
}
if (!pixels || width <= 0 || height <= 0) return DecodeStatus::Failed;
```

The first two branches own pixels. The third borrows them. A failed stb call cannot fall through to raw data. Keep the source alive through `memcpy`, release large decoded storage promptly, and leave staging-budget accounting separate. A later `std::variant<FileSource, EncodedBytes, RawRgba>` could make the three alternatives exclusive; it need not be part of the ownership edit.

**Check:** file, embedded compressed, embedded raw, malformed image, shutdown while waiting for staging, and DDS with existing mip levels. Do not send DDS through the ordinary RGBA path.

## 6. Keep editor policy readable without building a UI framework

- **Input:** [the `deliver` expression](../src/app/application.cpp#L58) mixes event classification with permission. Extract `shouldSendToCamera(event, capture)` with early returns: key-up always passes; key-down rejects text input and Ctrl; captured mouse events stop; motion requires the right button; preserve existing behavior for other events. Keep ImGui event processing first and velocity reset on text/focus loss separate. Test press W → focus a text field → release W → return to viewport.
- **Selection:** [scene-tree clicks](../src/app/ui.cpp#L210), [file clicks](../src/app/ui.cpp#L246), [viewport hits](../src/app/ui.cpp#L476) and reloads each write related fields. Name the three operations `selectFile`, `selectNode`, `clearNode`. A miss clears the node, not the file. An unavailable `pickableScene()` is not a miss. Keep weak ownership. Before adding another index, try the existing `FileEntry::nodeNames` lookup to find the file, then resolve the name in its live scene. Keep file paths out of the ray math.
- **Coordinates:** [the click test](../src/app/ui.cpp#L656) uses the central dock opening, but [`viewportRay`](../src/app/scene_picking.cpp#L12) maps against the full rendered viewport. Name these `interactionRect` and `renderRect`; don't collapse them. Name `9.f` as `pickDragThresholdPx * pickDragThresholdPx` with a 3 px threshold. Preserve the strict comparison and both press and release checks. Test after moving a divider, not only with symmetric panels.
- **Smallest useful extraction:** move [the projection conversion](../src/app/ui.cpp#L691) to `toGizmoProjection` beside the ImGuizmo adapter. State that it undoes Vulkan Y inversion and maps reversed depth with `z' = w - z`. Do not apply it to picking, which already expects reversed depth.

The file-local [EditorState](../src/app/ui.cpp#L64) is reasonable for one editor. Split by decisions first. Move state into an editor instance if independent windows, restart or tests need independent lifetimes. A class per panel would not solve selection ownership.

## 7. Make counters explain what and when they count

[`EngineStats::drawcallCount`](../src/vk_engine.h#L109) means visible surfaces, while `apiDrawCalls` counts recorded mesh draw calls. [CPU recording](../src/vk_engine.cpp#L772) increments both together; [GPU recording](../src/vk_engine.cpp#L801) counts runs while [GPU readback](../src/vk_engine.cpp#L593) reports an earlier slot's visibility. One indirect call can cover many surfaces.

**First change:** rename `drawcallCount` to `visibleSurfaces`, `apiDrawCalls` to `meshDrawApiCalls`, and [the two labels](../src/app/ui.cpp#L359) accordingly. Give `frametime` and `geometryRecordTime` `Ms` suffixes. The former [measures the engine call](../src/vk_engine.cpp#L831), not SDL input or the entire loop. Do not change measurement boundaries in a rename.

**Then separate availability from value.** [`refreshStats`](../src/app/ui.cpp#L288) infers readiness from timing sample count and `FRAME_OVERLAP`. [`GpuCuller::collect`](../src/gpu_culler.cpp#L178) already returns an optional result. Publish one optional visibility sample containing candidates, visible surfaces and triangles, with its mode and scene revision. Record the revision when dispatching, not when reading back. Clear or label stale samples on mode/scene changes. An empty scene is a valid zero; no readback yet is not. Keep the UI's 250 ms refresh interval separate from data validity.

**Profiler lesson:** [`GpuPass::CullDispatch`](../src/gpu_profiler.h#L7) doubles as the boundary of the top-level pass list. [Query reads](../src/gpu_profiler.cpp#L51) deliberately omit an unwritten optional tail, while [the UI](../src/app/ui.cpp#L308) repeats the boundary. Expose the top-level range once from the profiler. Keep the optional query last and nested under Geometry; never add it twice to total time.

**Check:** switch CPU → GPU → None with a populated scene, then reload with a different number of surfaces. Check waiting vs zero, the delayed counts, and that a mode change cannot display the old mode's sample as new.

## 8. Give each derived value one meaning

- [World bounds](../src/gpu_scene.cpp#L10) already store the transformed center. [`sortFarToNear`](../src/gpu_scene.cpp#L74) transforms the same local center again. After confirming refresh order for rebuilds and edits, use `obj.worldBounds.center - cameraPos`. Rename `DistanceKeys`' pair members to `distanceSquared` and `objectId` if touching both [CPU sorting](../src/cpu_draw_list.cpp#L24) and [GPU work preparation](../src/gpu_culler.cpp#L92). Keep squared distance and far-to-near order. An off-center mesh distinguishes its bounds center from its node origin.
- [Camera planes](../src/vk_engine.cpp#L841) are extracted for uniforms and [again on the CPU path](../src/vk_engine.cpp#L769). Derive one typed set from the current view-projection and pack it for Slang. Pass it to CPU preparation rather than adding a second mutable cache. [Shadow planes](../src/shadow_pass.cpp#L149) are different per cascade; leave them alone. Moving extraction out of the timed region changes what the benchmark measures, so document that separately.
- [The culling shader](../shaders/frustum_cull_comp.slang#L61) distinguishes a work index, object ID and command destination. Use those words instead of `t` and `id`. In a reordered list, work item 0 can refer to object 17. The command still needs `firstInstance = 17`, not 0. Keep opaque compaction and transparent fixed slots distinct: an invisible transparent item must overwrite its slot with `instanceCount = 0`.

**Keep the good duplication:** [CPU visibility math](../shared/rendering_math.cpp#L8) and [Slang visibility math](../shaders/frustum_cull_comp.slang#L33) express the same rule in their own languages. Compare results on known inputs instead of writing a macro language. By contrast, binary layouts really must match. [Shared records](../shaders/gpu_shared.h#L120) and [host size/offset assertions](../shaders/gpu_shared.h#L199) already address much of the older plan. Keep them.

## 9. Group resources by the condition that makes reuse safe

### Frame slot versus acquired image

[Six vectors](../src/vk_engine.h#L168) share one image index. [Creation](../src/vk_engine.cpp#L1035), [acquisition](../src/vk_engine.cpp#L256), [blitting](../src/vk_engine.cpp#L414), [presentation](../src/vk_engine.cpp#L505) and [teardown](../src/vk_engine.cpp#L1052) each reconstruct that relationship. Store a record per image instead:

```cpp
struct SwapchainImageState {
    VkImage image{};                 // borrowed from the swapchain
    VkImageView view{};
    VkSemaphore renderFinished{};
    VkFence presentFence{};
    bool initialized{};
    bool presentPending{};
};
```

After successful acquire, refer to `images[imageIndex]` once. Keep `imageIndex` for presentation. Keep the acquire semaphore, command buffer and last graphics timeline value on [FrameData](../src/vk_engine.h#L40). Slot 0 can acquire image 2. The [slot wait](../src/vk_engine.cpp#L232) and [presentation fence](../src/vk_engine.cpp#L267) answer different questions. Don't hide waits in a record destructor or infer presentation completion from graphics completion.

Preserve the early out on out-of-date acquire, continued drawing on suboptimal acquire, slot advancement after a submitted frame even on out-of-date present, and [deferred recreation at zero extent](../src/vk_engine.cpp#L1082). Keep transfer wait and signal scopes unchanged. This is a data-layout exercise, not a synchronization redesign.

### Texture slots versus frame slots

[`retargetGlobalTexture(int slot, ...)`](../src/vk_engine.cpp#L1488) uses `slot` for a texture index. Twelve lines later `applyPendingTextureWrites(uint32_t slot)` means a frame slot. Rename parameters `textureSlot` and `frameSlot` before moving anything. Keep fresh reservation, lookup by `(view, sampler)` and deferred retargeting distinct. [The first two](../src/vk_engine.cpp#L1457) can share one private fresh-slot allocator, not one public function with a `bool deduplicate` switch.

`globalTextureCount` advances on allocation; [forgetting a view](../src/vk_engine.cpp#L1508) erases lookup entries, not descriptor slots. `nextTextureSlot` states this better than a live-count name. Repeated imports can consume the fixed capacity; reaching it calls `abort`. That is a separate capacity-policy issue. Do not start recycling indices on scene destruction without proving no in-flight frame, pending write or material still references them.

### C++ lifetime versus GPU lifetime

[Buffer and image destructors](../shared/vk_types.h#L24) enqueue work through [the active deletion queue](../shared/vk_deletion_queue.cpp#L67). [Shutdown](../src/vk_engine.cpp#L155) stops workers, waits, releases owners and flushes queued work. Teach this distinction in the types: a private `retire()` per wrapper can share the destructor and move-assignment cleanup rule. Keep moved-from handles empty and retire the old destination exactly once. Don't replace deferred release with immediate Vulkan destruction just because a scope ended. A generic handle template would obscure the image-view-before-image rule.

## 10. Practice one extraction without a renderer

[`computeShadowCascades`](../shared/rendering_math.cpp#L75) is a good study example. It chooses a light basis, splits the camera range, builds corners, fits a sphere, snaps it to texels and builds reverse-depth matrices. These are distinct mathematical choices, not six reasons to add classes.

1. Start with [the split calculation](../shared/rendering_math.cpp#L92). Extract a file-local `cascadeSplitDistance(nearDistance, farDistance, fraction)` and name `0.7f` as the logarithmic weight. Keep the loop and `previousSplit` visible. Leave the public API unchanged.
2. Before changing more, extend [the existing exercise runner](../exercises/rendering_exercises.cpp#L304) through the public `computeShadowCascades` result. Use positive near distance, greater shadow distance, a valid aspect and map size, and a nonzero light direction. Check strictly increasing splits ending at shadow distance within tolerance, finite matrices for a vertical light, and positive texel sizes and depth ranges.
3. For a stronger check, transform known slice corners by the returned matrix and check clip coverage with a tolerance for texel snapping. Follow [the independent corner reference](../exercises/rendering_exercises.cpp#L177): derive expected behavior another way instead of copying the production formula into a test.
4. Stop if the remaining loop reads clearly. Extract corner generation only if you can name its inputs and output more clearly than the loop. Avoid a helper with a dozen scalar parameters or a new heap allocation.

From an MSVC developer shell, the existing [exercise target](../README.md#L202) needs no renderer launch:

```sh
cmake --build cmake-build-debug-visual-studio --target rendering_exercises
ctest --test-dir cmake-build-debug-visual-studio -R "^rendering_exercises$" --output-on-failure
```

These checks cover CPU math only. For future renderer edits, build the Debug `demo` target separately. When explicitly running renderer checks, inspect the affected interaction and normal shutdown with Vulkan validation; report build, visuals and diagnostics independently.

## 11. Make the next reader's starting point accurate

- [README controls](../README.md#L161) call CPU culling the default; [the initializer](../src/vk_engine.h#L192) selects GPU. [The selection text](../README.md#L173) excludes viewport picking; [the click handler](../src/app/ui.cpp#L670) implements it. Describe the streamed Assimp route separately from fastgltf. Document the box-center pivot and origin fallback used by [the navigator](../src/app/ui.cpp#L678).
- Replace stale location comments with rules. [The `setScene` comment](../src/vk_engine.cpp#L578) names `updateScene` but `draw` rebuilds. [The shader comment](../shaders/frustum_cull_comp.slang#L21) points to `writeCullDescriptor` in the engine, while [`GpuCuller::writeDescriptor`](../src/gpu_culler.cpp#L77) writes the bindings. Better: “Each idle frame slot binds the object table for its current scene revision.” Keep comments like [why depth planes use lower/upper](../shared/rendering_math.cpp#L48).
- [CMake](../CMakeLists.txt#L41) uses filenames for compute and source substring matches for graphics. A comment mentioning `vertexMain` can look like an entry point. Prefer explicit source/stage/entry/output rows and one compile helper. Preserve column-major compilation, include dependencies, current output names, [generated startup checks](../CMakeLists.txt#L98) and [staging](../CMakeLists.txt#L115). Compare the full output list before and after; an include-only file is not a shader target.
- [The older maintainability plan](MAINTAINABILITY_REFACTORING_PLAN.md) contains useful history. Do not redo its CPU draw-list or shared layout work. [`CpuDrawList`](../src/cpu_draw_list.cpp#L18) already owns filtering and sorting, and [`recordMeshPasses`](../src/vk_engine.cpp#L633) already preserves opaque → guides → transparent and invalidates bindings after guides. Use those as examples when extracting other code.

## A review routine you can reuse

For each small change, write down the answers before moving files:

1. **What does the caller want?** “Select a present mode,” not “change two fields.”
2. **What must always be true afterward?** A membership change invalidates the old object table; a transform edit updates descendants.
3. **What does this value identify, and when is it valid?** A path, job, object, frame slot and image are different identities. A delayed sample needs a time or revision.
4. **What should remain visible?** Keep ordering, waits, failure paths and ownership transfers at the call site. Hide repetitive construction and local arithmetic.
5. **What counterexample could prove me wrong?** Same-path reload, an empty scene becoming nonempty, an off-center mesh, or a key released while typing.
6. **Did the edit reduce what the reader must remember?** If you only moved the same dependencies behind more files or getters, undo the split.

A useful first review is one small diff with one rule, one counterexample and one check. Keep renames, data reshaping and behavior changes separate so you can explain exactly why each change matters.
