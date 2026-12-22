# Clean code recommendations for vk-playground

A study guide. Each section names one design rule, shows where the code breaks it, and gives a fix you can apply. Use it to learn the rule first and to clean this repo second.

**Scope.** Static review of `src/`, `shared/`, `shaders/`, `exercises/` and the CMake files (about 10,400 lines). Line numbers refer to the checkout on 2026-12-11; use the symbol names if lines move. No build, runtime, visual or validation check was run. Code samples are proposals, not applied patches.

**How to read it.**

1. Read §1 (what already works). Those files are your models.
2. Read §2–§14 in order. Each section ends with a small exercise or a list of candidates.
3. §15 lists bugs found on the way. They are not style issues; fix them first, one at a time.
4. Use §16 (file-by-file checklist) when you touch a file.
5. §17 gives a safe order for the work.

---

## 1. What already works — copy these patterns

| Pattern | Where | Why it works |
|---|---|---|
| A frame you can read top to bottom | `VulkanEngine::draw`, `src/vk_engine.cpp:528-551` | Ten lines name every pass in order. The detail lives one call down. Keep this shape for every "orchestrator" function. |
| Passes that do not know the engine | `src/shadow_pass.*`, `src/bloom_pass.*`, `src/gpu_scene.*`, `src/gpu_culler.*` | They take explicit handles and a settings struct. None includes `vk_engine.h`. You can read each one alone. |
| Pure, tested math | `shared/rendering_math.*`, `exercises/rendering_exercises.cpp` | No Vulkan, no globals. Table-driven test cases (`BoxCase`) and an independent reference (`cornerBounds`). |
| One CPU/GPU layout header | `shaders/gpu_shared.h` | Both C++ and Slang include it. `static_assert(offsetof(...))` catches layout drift at compile time. |
| Comments that say *why* | `vk_engine.cpp:1054-1055`, `:522-525`; `vk_engine.h:102-103` (`UploadedLights`) | They state the rule the code must keep, not what the next line does. |
| A small, cohesive type | `RollingStat`, `vk_engine.h:55-84` | One job, a tiny public API, private data, no dependencies. |
| A clean parser | `src/model/dds.cpp:1-30` | Named offsets, `readU32` through `memcpy`, returns `std::optional`, `enum class DdsBlockFormat`. |
| RAII for C-owned memory | `shared/runtime_paths.cpp` | `std::unique_ptr<char, decltype(&SDL_free)>`. Use the same shape for `stbi_load` and `NFD` paths. |
| Clear threading notes | `src/asset_streamer.h` | Each method says which thread may call it. Taskflow is forward-declared, so it stays out of the header. |
| A template that removes duplication | `recordMeshPasses`, `vk_engine.cpp:636-656` | CPU and GPU draw paths share one pass order; only the draw callbacks differ. |

The rest of this guide is mostly about bringing older code (from the vkguide.dev start) up to the level of these files.

---

## 2. One type, one job

**Rule.** A class should have one reason to change. If you need "and" to describe it, split it.

**Where it breaks.** `VulkanEngine` (`vk_engine.h:138-345`, `vk_engine.cpp`, 1,520 lines) owns:

- the SDL window and DPI setup (`init`, `:63-79`)
- instance, device and VMA setup (`initVulkan`, `:855-964`)
- the swapchain and its per-image sync objects (`:966-1119`)
- the bindless texture table (`addGlobalTexture`, `reserveGlobalTexture`, `retargetGlobalTexture`, `forgetGlobal*`, `pendingTextureWrites`, `:1439-1520`)
- default textures and samplers (`initDefaultData`, `:101-153`)
- the tonemap pipeline (`initPostProcessPipeline`, `recordTonemapPass`)
- ImGui setup (`initImGui`, `:1178-1254`)
- lights, shadows, stats, camera projection and the frame loop.

It also has about 60 public data members. `ui.cpp` and `asset_streamer.cpp` read and write them directly (for example `engine->greyImage`, `engine->timelineValue`, `engine.presentMode`).

**Why it matters.** To change one thing (say, swapchain recreation) you must read code about textures and ImGui too. Any file that includes `vk_engine.h` can change any field, so you cannot know who changes `resizeRequested` without a search.

**Fix: extract types along the seams that already exist.** The member groups and the comments already show them:

```cpp
// swapchain.h — owns the swapchain and everything sized by its image count
struct SwapchainImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkSemaphore renderFinished = VK_NULL_HANDLE;
    VkFence presentFence = VK_NULL_HANDLE;
    bool initialized = false;     // has been presented at least once
    bool presentPending = false;  // presentFence not yet waited on
};

class Swapchain {
public:
    bool create(const DeviceContext& ctx, SDL_Window* window, VkPresentModeKHR mode);
    void destroy();
    std::optional<uint32_t> acquire(VkSemaphore imageAvailable);   // nullopt: out of date
    bool present(VkQueue queue, uint32_t index);                   // false: needs recreate
    VkExtent2D extent() const;
    VkFormat format() const;
private:
    std::vector<SwapchainImage> images_;
    ...
};

// bindless_textures.h — the global texture array and its deferred writes
class BindlessTextureTable {
public:
    uint32_t add(VkImageView, VkSampler);           // dedups
    uint32_t reserve(VkImageView placeholder, VkSampler);
    void retarget(uint32_t slot, VkImageView, VkSampler, uint32_t currentFrameSlot);
    void applyPending(uint32_t frameSlot);
    void forget(VkImageView);
    void forget(VkSampler);
private:
    struct Key { VkImageView view; VkSampler sampler; auto operator<=>(const Key&) const = default; };
    std::map<Key, uint32_t> slots_;
    ...
};
```

Other good candidates: `DefaultResources` (white/grey/black/checker images and the two samplers), `TonemapPass` (same shape as `BloomPass`), and `EditorImGui` (pool + init + shutdown).

**Pass a frame context instead of re-reading engine state.** Every `record*Pass` starts with `const uint32_t slot = getCurrentFrameSlot();` and many call `getCurrentFrame()` again. Build one value per frame and pass it down:

```cpp
struct FrameContext {
    VkCommandBuffer cmd;
    uint32_t slot;                 // frameNumber % FRAME_OVERLAP
    FrameData& frame;
    uint32_t swapchainImageIndex;
};
void recordTonemapPass(const FrameContext& ctx);
```

This also makes the order rule visible: a function that takes a `FrameContext` can only run inside a frame.

**Small, local cases of the same rule.**

- `RollingStat` (`vk_engine.h:55`) is a general utility living in the engine header. Move it to `shared/rolling_stat.h`.
- `MeshPipelines::buildPipelines(VulkanEngine*)` (`vk_engine.cpp:1315`) takes the whole engine to read four values (device, set layout, two formats). `EditorGuides::init` already takes only what it needs. Do the same.
- `drawGeometry` is public and has a general name, but it is only the CPU path; its partner `drawGeometryGpuCulled` is private. Rename to `drawGeometryCpu` and make both private.
- `ui.cpp` `Editor::handleUi` (`:573-702`, 130 lines) does the main menu, file loading, click picking, gizmo shortcuts, the orientation widget and the gizmo projection fix. Split into `drawMainMenu`, `handlePicking`, `drawTransformTools`, and keep `handleUi` as a short list of calls, like `draw()`.

**Exercise.** Extract `BindlessTextureTable`. It has no rendering logic, so a behavior-preserving move is easy to check: the engine should call it in exactly the places that call the old methods today.

---

## 3. Keep data that changes together in one place

**Rule.** If two values must always have the same length, index or lifetime, put them in one struct. Parallel containers let them drift.

**Where it breaks.**

- Six parallel vectors indexed by swapchain image (`vk_engine.h:168-173`): `swapchainImages`, `swapchainImageViews`, `swapchainRenderSemaphores`, `swapchainImageInitialized`, `swapchainPresentFences`, `swapchainPresentPending`. `createSwapchain` must resize all six (`:1037-1044`) and `destroySwapchain` must clear all six (`:1056-1079`). The `SwapchainImage` struct in §2 removes that work. It also removes `std::vector<bool>`, which is a bit-packed special case, not a real container of `bool`.
- `ShadowCascadeSet` (`shared/rendering_math.h`) holds parallel arrays (`viewProj`, `splitFar`, `texelWorldSize`, `depthRange`). Use `struct Cascade {...}; std::array<Cascade, kShadowCascadeCount>`.
- `std::map<std::pair<VkImageView, VkSampler>, int>` (`vk_engine.h:176`) makes readers decode `entry.first.first` (`vk_engine.cpp:1511`). A named key struct says `entry.first.view`.
- `std::pair<float, uint32_t>` sort keys in `gpu_scene.h` and `cpu_draw_list.h`. Use `struct SortKey { float distanceSq; uint32_t objectId; };`.
- `AssetStreamer`: `ParseResult` and `LoadJob` both hold `vertexBytes` and `indexBytes`; `job.textureRoles` repeats `TextureRequest::role`.
- Three parallel model families: `Model` → `SceneImport` → `LoadedScene`, with `Mesh`/`MeshImport`/`MeshAsset`, `MaterialInfo`/`MaterialImport`/`GLTFMaterial`, and `unitsPerMeter` plus `lights` in all three. Decide which stage owns each field. Ideally `Model` (Assimp) is a private detail of `importModel`, and `SceneImport` is the only CPU format.

**Exercise.** Replace the six swapchain vectors with `std::vector<SwapchainImage>`. Count how many lines `createSwapchain` and `destroySwapchain` lose.

---

## 4. Make the owner apply the consequences

**Rule.** A caller should state one intent. The type that owns the state should do everything that intent requires. If the caller must "remember a second step", the API is wrong.

**Where it breaks.**

- **Present mode.** The Stats panel (`ui.cpp:349-355`) does:
  ```cpp
  engine.presentMode = modes[current];
  engine.resizeRequested = true;
  ```
  The UI must know that a mode change needs a swapchain rebuild. Fix: `engine.setPresentMode(mode)`, which sets the field and requests the rebuild.
- **Resize.** `Application::run` sets `engine.resizeRequested = true` (`application.cpp:48`) and `Application` also has its own `resizeRequested` field (`application.h:17`) that nothing reads. Fix: delete the dead field; give the engine `onWindowResized()`.
- **Transforms.** After the gizmo changes a node, the caller must call `node->refreshTransform` and then `engine->markTransformsDirty(node)`. Fix: one `engine.setLocalTransform(node, matrix)` (or a scene method) that does both.
- **Gizmo mode.** `TransformGizmo::operation` and `localSpace` are public fields (`transform_gizmo.h`); `ui.cpp` writes them in six places, and the class tracks changes with `previousOperation_` that only works if callers behave. Fix: `setOperation()` and `toggleLocalSpace()`.
- **Light data.** `drawLights` clamps `innerConeAngle` to `outerConeAngle` in the UI. The rule belongs to the light (a setter or the import step), so every writer obeys it.

**Exercise.** Add `VulkanEngine::setPresentMode`. Then search for every other place where the UI writes two engine fields in a row. Each one is a candidate for the same fix.

---

## 5. Lifetimes: RAII and one teardown verb

**Rule.** Tie cleanup to scope (RAII). When you cannot, use one verb and one signature for teardown, everywhere.

**Where it breaks.**

- **Manual cleanup that can be skipped.** `main.cpp` runs `Application app; app.run(); app.cleanup();`. If `run()` throws, `cleanup()` never runs. `Application::cleanup` uses an `isInitialized` flag that the constructor always sets. Fix: move the body to `~Application()` and delete the flag and `cleanup()`.
- **A 70-line ordered teardown.** `VulkanEngine::cleanup` (`vk_engine.cpp:155-228`) mixes three styles: assigning `= {}` to RAII members to fire destructors early, calling `destroy`/`cleanup`/`release` on sub-objects, and raw `vkDestroy*` calls. The order is correct but nothing enforces it. Fix in two steps:
  1. Give each extracted type (§2) a destructor or one `destroy()` that releases only what it owns.
  2. Declare members in creation order so reverse destruction order is correct by default, and keep explicit calls only where the device must outlive them.
- **Five verbs for one idea.** `assetStreamer.shutdown()`, `editorGuides.cleanup(device)`, `meshPipelines.clearResources(device)`, `shadowPass.destroy(device)`, `gpuScene.release()`. Some store the device, some ask for it again (`GpuCuller::destroy(VkDevice)` although `init` already stored `device_`). Pick one: `void destroy();` with the device stored at `init`.
- **Shared pipeline layout with awkward ownership.** `MeshPipelines` stores one layout in two places (`opaquePipeline.layout`, `transparentPipeline.layout`), so `clearResources` (`:1415-1437`) needs a branch to destroy it once. Store the layout once as its own member.
- **Global deletion queue.** `vkutil::setDeletionQueue(&deletionQueue)` (`vk_engine.cpp:959`) sets a global used by every `AllocatedImage`/`AllocatedBuffer` destructor. It works, but it is invisible state and an ordering rule (`setDeletionQueue(nullptr)` must come before `vmaDestroyAllocator`). At minimum, document the rule in `vk_deletion_queue.h`. Longer term, pass the queue (or a small `GpuContext`) to the code that creates resources.
- **Two RAII styles in one class.** `BloomPass` owns its image through `AllocatedImage` but its mip views as a raw array, and destroys them through `deferDestroyImage(VK_NULL_HANDLE, view, VK_NULL_HANDLE)` (`bloom_pass.cpp:63`). It works, but the call reads as "destroy an image". Add `deferDestroyImageView(VkImageView)`.
- **Same pair of declarations twice.** `deferDestroyBuffer`/`deferDestroyImage` are declared in both `vk_types.h:19-20` and `vk_deletion_queue.h:46-47`. Declare once.
- **Repeated destructor logic.** `AllocatedImage` and `AllocatedBuffer` repeat the same "if anything is set, defer destroy" code in the destructor and in move-assign. A private `reset()` used by both removes the copy.
- **Manual free paths.** `AssetStreamer::decodeTexture` (`asset_streamer.cpp:254-278`) uses a `bool fromStbi` flag and three `stbi_image_free` calls, plus a `const_cast`. Use `std::unique_ptr<unsigned char, decltype(&stbi_image_free)>` for stb memory and `std::span<const unsigned char>` for the raw case.

**Exercise.** Make `Application` RAII. Then list every teardown method in the repo and rename them to one verb.

---

## 6. Make illegal states impossible to write

**Rule.** Use the type system to rule out wrong values. Prefer `enum class` to strings, `std::optional` to sentinels, and one state enum to a set of booleans.

**Where it breaks.**

- **String texture roles.** `model.cpp` builds `"texture_diffuse"`, `"texture_normal"`, … and `importModel` (`vk_loader.cpp:585-724`) tests them with an `if/else if` chain. A typo compiles and silently drops a texture. Fix: `enum class TextureSlot { BaseColor, Normal, Metallic, Roughness, Occlusion, Emissive, ... };`.
- **`-1` sentinels everywhere.** `MaterialImport` has seven `int` texture fields where `-1` means "none" (`scene_import.h:21-27`); `importModel` uses `int64_t metallicModelIndex = -1`; `onImported` repeats `material.x >= 0 ? slotFor(...) : -1` five times; `shadowLightIndex = -1` means "sun"; `UploadedLights::firstDirectional = -1`. Fix: `std::optional<uint32_t>` on the CPU side. Where the value must cross to the GPU as an int, name it once (`constexpr int32_t kNoTexture = -1;` in `gpu_shared.h`) and convert at the boundary.
- **Implicit state machine.** `LoadJob` (`asset_streamer.h`) tracks progress with `importing`, `geometryRecorded`, `registered` and two counters. `job.geometryRecorded = (job.vertexBytes == 0);` uses one flag for two meanings. Fix:
  ```cpp
  enum class LoadPhase { Importing, UploadingGeometry, Registering, StreamingTextures, Done };
  ```
  Each phase has one exit condition, and the UI can show it.
- **A count used as a flag.** `GpuCuller` uses `pendingCandidates == 0` to mean "nothing pending". A real zero-candidate frame looks the same. Use `bool pending` or `std::optional<PendingStats>`.
- **"Exactly one of these is set".** `DeletionQueue::Entry` has five handle fields where exactly one of buffer/image/sampler is meant to be set. Use `std::variant<BufferEntry, ImageEntry, SamplerEntry>`.
- **Float used as a mode flag.** `editor_grid.slang` reads `guides.viewportMode.z` and tests `< 0.5` / `> 0.5`; C++ writes `push.viewportMode.z = 1.f` (`editor_guides.cpp:82`). Use a `uint mode` field and a named enum in `gpu_shared.h`.
- **Raw `uint32_t` for an enum.** `PostSettings::tonemapOperator` is a `uint32_t` with a `// TONEMAP_*` comment, and `drawPostProcessing` maps a `"ACES\0Khronos Neutral\0Reinhard\0"` string by index. Use `enum class TonemapOperator : uint32_t { Aces = TONEMAP_ACES, ... }` (as `LightType` already does in `scene.h:20`) plus one name table.
- **Double optional.** `loadGltf` returns `std::optional<std::shared_ptr<LoadedScene>>`; a null pointer already means "no scene".
- **Mixed signedness for one concept.** Texture slots are `int` in `addGlobalTexture` and `uint32_t` in `globalTextureCount`. Pick `uint32_t` and use `std::optional` for "none".

**Exercise.** Replace the texture role strings with an enum. The compiler will show you every place that depended on them.

---

## 7. One error policy

**Rule.** Decide once how the program reacts to each kind of failure, write it down, and follow it.

A simple policy for this project:

| Failure | Reaction |
|---|---|
| Programmer error (broken invariant) | `assert`, plus a check that survives Release if continuing would corrupt memory |
| Vulkan call that must succeed | `VK_CHECK` (prints expression and location, then aborts) |
| Setup that can fail on a user's machine (missing file, no suitable GPU) | `throw std::runtime_error` with a clear message; `main` catches and reports |
| Recoverable runtime failure (one model fails to load) | return `std::optional` / an error enum, log once, keep running |

**Where it breaks.**

- Four styles side by side: `fmt::println(...); abort();` (`vk_engine.cpp:1318-1327`, `:1464-1465`, `ShadowPass::init`), `throw std::runtime_error` (`vk_engine.cpp:54`, `:1029`), `VK_CHECK`, and `bool` returns (`loadShaderModule`). `PipelineBuilder::buildPipeline` prints and returns `VK_NULL_HANDLE`; `createComputePipeline` aborts.
- **Unchecked results.**
  - `vkCreateDescriptorPool` in `DescriptorAllocator::initPool` (`vk_descriptors.cpp:54`) ignores its result.
  - vk-bootstrap results call `.value()` with no check (`vk_engine.cpp:878`, `:927`, `:938`, `:946`, `:948`). If no GPU fits, the program dies with no useful message. `createSwapchain` already shows the right way (`:1026-1030`).
  - `SDL_Init`, `SDL_CreateWindow` (`:66`, `:77`), `SDL_Vulkan_CreateSurface` (`:884`), `NFD_Init` (`application.cpp:24`), `vmaCreateAllocator` (`:958`).
- **`VK_CHECK` itself** (`vk_types.h`) prints with `fmt::print` and no newline, gives no file or line, and needs `<cstdlib>` for `abort`. An inline function with `std::source_location` prints more and keeps `fmt` out of the header:
  ```cpp
  void vkFail(VkResult r, const char* expr, std::source_location loc);   // in a .cpp
  #define VK_CHECK(x) do { VkResult r_ = (x); if (r_ != VK_SUCCESS) vkFail(r_, #x, std::source_location::current()); } while (0)
  ```
- **Mixed log sinks.** `std::cout` (`vk_loader.cpp:238`), `std::cerr` (`model.cpp`, `generateEmissiveLights`), `fmt::print`, `fmt::println`, and `std::fprintf(stderr, ...)` (`main.cpp`). Pick one (e.g. `fmt::println(stderr, ...)`) behind a tiny `log::error` / `log::info` wrapper.
- **`assert` on file data.** `loadImage` (`vk_loader.cpp:31-108`) uses `assert` to check decoded input. Asserts vanish in Release; bad files are not programmer errors. Return `std::nullopt`.

**Exercise.** Write the policy table into `README.md` (or a short `docs/ERRORS.md`). Then fix the unchecked calls listed above.

---

## 8. One source of truth

**Rule.** Every number or name that two places must agree on should be written once. Derive the rest.

**Where it breaks — CPU/GPU.**

| Value | Written in | Fix |
|---|---|---|
| Tonemap workgroup size 16 | `post_process_comp.slang` `[numthreads]`, `vk_engine.cpp:398` (`/ 16.0`) | `POST_GROUP_SIZE` in `gpu_shared.h`; integer `divideRoundUp(width, POST_GROUP_SIZE)` |
| Bloom workgroup size 8 | `bloom_comp.slang`, `bloom_pass.cpp:135` (`+ 7) / 8`) | `BLOOM_GROUP_SIZE` in `gpu_shared.h` |
| Global texture binding `1` | `vk_engine.cpp:1286`, `:1450`; `input_structures.slang` | `GLOBAL_BINDING_TEXTURES` beside `GLOBAL_BINDING_OBJECTS` |
| Scene uniform binding `0` | `vk_engine.cpp:1285`, `:1303`; `input_structures.slang` | `GLOBAL_BINDING_SCENE` |
| Binding flags array size `4` | `vk_engine.cpp:1291-1293` | `std::size(bindFlags)`, or build flags alongside each `addBinding` |
| Guide push constants | `editor_guides.cpp:8-12` and `editor_grid.slang` | Move `GuideConstants` into `gpu_shared.h` |
| Shadow cascade count | `SHADOW_CASCADE_COUNT` (shaders), `kShadowCascadeCount` (`rendering_math.h:36`), `static_assert` in `shadow_pass.cpp:19` | Keep the assert, or include one constant from the other |
| Alpha cutoff `0.5` | `basic.slang`, `shadow.slang` ("same cutoff as basic.slang") | `MATERIAL_ALPHA_CUTOFF` in `gpu_shared.h` |
| `DrawIndexedIndirectCommand` | local to `frustum_cull_comp.slang`, asserted in `vk_types.h:138` | Move to `gpu_shared.h` |
| Layout `static_assert`s | `gpu_shared.h`, `vk_types.h:125-138`, `editor_guides.cpp:12` | All beside the struct definitions in `gpu_shared.h` |

**Where it breaks — C++ only.**

- `frames[frameNumber % FRAME_OVERLAP]` in `getCurrentFrame` (`vk_engine.cpp:852`) repeats the formula in `getCurrentFrameSlot` (`vk_engine.h:253`). Write `return frames[getCurrentFrameSlot()];`.
- ImGui `MinImageCount = 3; ImageCount = 3;` (`vk_engine.cpp:1241-1242`) is hard-coded while the real swapchain image count comes from vk-bootstrap.
- Camera FOV/near/far live in `vk_engine.cpp:45-47` but belong to `Camera`; `run()` builds the projection and `updateShadowCascades` copies the same constants into `ShadowCamera`. Let `Camera` own them and expose `projection(aspect)`.
- `GpuProfiler::init(..., FRAME_OVERLAP)` takes a frame count as a parameter although `frame_overlap.h` already defines it.
- Mip-count formula `floor(log2(max(w,h))) + 1` in `vk_resources.cpp`, `vk_images.cpp` and `bloom_pass.cpp` (bloom uses `min` on purpose). Write `mipLevelCount(VkExtent2D)` once and comment the bloom case.
- ImGui panel titles ("Scene", "Files / Inspector", "Stats", …) appear in each `Begin()`, in the dock builder, in the View menu and in `FindWindowByName`. One typo breaks the layout silently. Use named constants.
- Gizmo labels: the toolbar says "Move", the menu and the enum say "Translate". One table `{operation, label, shortcut}` used by the toolbar, the menu and the shortcut handler.
- Yaw/pitch conventions live in three places with different signs: `Camera::getRotationMatrix`, `drawOrientationWidget`, and `drawLights`. Give `Camera` `forward()` and `setLookDirection()`, and use one helper for light directions.
- The DDS header read appears in `dds.cpp` and `asset_streamer.cpp`; extension lowercasing in `model.cpp:74` and `asset_streamer.cpp:27`.
- `glm::max(x, glm::max(y, z))` five times in `vk_loader.cpp`; `model.cpp` uses `std::max({...})`. Add `maxComponent(glm::vec3)`.
- Finite-value checks repeated in `scene_picking.cpp`, `transform_gizmo.cpp`, `orientation_widget.cpp` and `ui.cpp`. Add `allFinite(vec3)`, `allFinite(mat4)` in one header. (Note: `scene_picking.cpp` tests `isfinite(x + y + z)`, which can overflow for large finite values; check each component.)
- Exponential smoothing `0.9f`/`0.1f` written four times in `GpuProfiler::collect`.

**Exercise.** Add `POST_GROUP_SIZE` and `BLOOM_GROUP_SIZE` to `gpu_shared.h` and use them on both sides. That one change teaches the whole pattern.

---

## 9. Name every number that is not obvious

**Rule.** A literal is fine when its meaning is plain (`0`, `1`, `2` in `x / 2`). Anything else gets a name, and the name says *why*.

Good example already in the repo: `constexpr float firstCascadeDivisor = 400.f;` in `shadow_pass.cpp`, and `kUploadBytesPerFrame` / `kStagingBudgetBytes` with comments in `asset_streamer.cpp`.

**Unnamed values to fix (sample).**

| Where | Literal | Suggested name |
|---|---|---|
| `vk_engine.cpp:73-74` | `1280`, `720`, `0.8f` | `kMinWindowSize`, `kInitialWindowFraction` |
| `vk_engine.cpp:79` | `640, 480` | `kMinWindowExtent` |
| `vk_engine.cpp:327` | `{0.020f, 0.022f, 0.025f, 1}` | `kViewportClearColor` |
| `vk_engine.cpp:129-131` | `16` (checker) | `kCheckerSize` |
| `vk_engine.cpp:933` | `16.f` | `kMaxAnisotropy` |
| `ui.cpp` picking | `9.f` | `kClickDragRadiusPx = 3.f`, compare to its square |
| `ui.cpp` camera menu | `0.1f, 1000.f`, and "up to 1000" in a tooltip | `kMinMoveSpeed`, `kMaxMoveSpeed` |
| `ui.cpp` `refreshStats` | 250 ms | `kStatsRefreshInterval` |
| `ui.cpp` `drawDockspace` | `0.22f`, `0.30f` | `kLeftPanelFraction`, `kBottomPanelFraction` |
| `application.cpp:37` | `0.1f` | `kMaxFrameSeconds` |
| `application.cpp:19-21` | `(4, 3, 4)`, `atan(3/sqrt(32))` | `kStartEye`; derive pitch from eye and target |
| `camera.cpp` | `200.f` mouse divisor | `kMouseLookSensitivity` |
| `model.cpp:204` | `1.57079632679f` | `glm::half_pi<float>()` |
| `scene.h` | `0.785398f` | `glm::quarter_pi<float>()` |
| `vk_loader.cpp` `importModel` | roughness `0.8f` | `kDefaultRoughness` |
| `vk_loader.cpp` `generateEmissiveLights` | `0x1FFFFF`, `<< 21`, `<< 42` | `packCell(glm::ivec3)` with a comment, or hash `glm::ivec3` |
| `rendering_math.cpp` cascades | `0.7f` (lambda), `16.f`, `0.99f` | `kSplitLambda`, `kRadiusQuantum`, `kUpHintThreshold` |
| `vk_pipelines.cpp` | `dynamicStateCount = 7` | `std::size(state)` |
| `bloom_pass.cpp` | `maxMips = 6` | keep the name, add *why* 6 |
| `editor_guides.cpp` | `vkCmdDraw(cmd, 3, ...)`, `18` | `kGridVertexCount`, `kAxesVertexCount` |
| `frustum_cull_comp.slang` | `cullStats[0]`, `[1]` | `kStatSurfaces`, `kStatTriangles` |
| `basic.slang` `shadePBR` | `0.045f`, `0.08f`, `0.28f` | named `static const` at the top |
| `dds.cpp` `fromDxgi` | `70`–`99` | DXGI names |

**Exercise.** Pick one file and name every literal that made you stop and think. If you cannot name it, you have found a value you do not understand yet.

---

## 10. Short functions, short parameter lists

**Rule.** A function should do one thing at one level of detail. Its name should tell you what; its body should be a few named steps. When a function takes many parameters that travel together, give them a struct.

**Long functions to split.**

| Function | Lines | Suggested parts |
|---|---|---|
| `Editor::handleUi`, `ui.cpp:573-702` | 130 | `drawMainMenu`, `handlePicking`, `drawTransformTools` |
| `AssetStreamer::onImported`, `asset_streamer.cpp:293-424` | 130 | `buildMaterials`, `buildMeshes`, `buildNodes`, `scheduleTextureDecodes`; rename `slotFor` to `reservePlaceholderSlot` (it reserves *and* records) |
| `importModel`, `vk_loader.cpp:585-724` | 140 | `mergeMeshes`, `bindMaterialTextures`, `buildMaterialConstants`, `collectInstances` |
| `drawLights`, `ui.cpp:389-475` | ~90 | `drawLightEditor(SceneLight&, index)`; move pitch/yaw math out |
| `TransformGizmo::draw`, `transform_gizmo.cpp:42-144` | ~100, 9 params | parameter struct (below); RAII guard for `PushID`/`PopID` |
| `drawOrientationWidget`, `orientation_widget.cpp:36-154` | ~120 | `validInputs`, `inputPolicy`, `applyRotation` |
| `AssetStreamer::recordUploads`, `:464-545` | ~80 | pure `planGeometryChunk(total, copied, budget)` + recording |
| `computeShadowCascades`, `rendering_math.cpp:75-146` | ~70 | `frustumSliceCorners`, `cascadeBoundingSphere`, `snapToTexelGrid` |
| `VulkanEngine::cleanup`, `vk_engine.cpp:155-228` | 70 | disappears with §5 |
| `initVulkan`, `vk_engine.cpp:855-964` | 110 | `createInstance`, `selectPhysicalDevice`, `createDevice`, `createAllocator` |
| `Application::run`, `application.cpp:27-83` | 55 | `handleWindowEvent(e)`, `bool shouldCameraReceive(e, io)` |
| `ShadowPass::record` | ~60 | `recordCascade(cmd, i)` |
| `GpuScene::flushDirty`, `uploadPersistentBuffers` | 40–45 each | `ensureStagingCapacity`, `coalesceCopyRegions` |
| `ddsAverageLinearColor`, `dds.cpp` | ~60 | `readDdsHeader`, `decodeBc1Palette`, `averageSrgbBlock` |

**Long parameter lists.**

- `vkutil::transitionImage(cmd, image, oldLayout, newLayout, srcStage, srcAccess, dstStage, dstAccess, aspect)` — nine positional arguments, and two of them are easy to swap. A named pair makes call sites read like a sentence:
  ```cpp
  struct SyncScope { VkPipelineStageFlags2 stage; VkAccessFlags2 access; };
  transitionImage(cmd, drawImage.image,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                  /*after*/  {COLOR_ATTACHMENT_OUTPUT, COLOR_ATTACHMENT_WRITE},
                  /*before*/ {COMPUTE_SHADER, SHADER_READ});
  ```
  Common pairs can become named constants (`kColorWrite`, `kComputeRead`).
- `TransformGizmo::draw` (9 parameters) and `drawOrientationWidget` (5): view, projection, viewport rect and clip rect travel together. Make `struct ViewportState { glm::mat4 view, projection; ImRect render, clip; bool pointerFree; };`. Use ImGui's `ImRect` instead of rebuilding `clipPosition + clipSize` in four places.

**Clever loops.** `for (uint32_t mip = mipCount_ - 1; mip-- > 0;)` (`bloom_pass.cpp:147`) is correct but makes every reader stop, and it wraps around if `mipCount_` is ever 0. It visits `mipCount_ - 2` down to `0`. A signed index says that plainly and cannot wrap: `for (int mip = static_cast<int>(mipCount_) - 2; mip >= 0; --mip)`.

**Exercise.** Split `Editor::handleUi` until it looks like `VulkanEngine::draw`: a list of calls you can read in ten seconds.

---

## 11. Keep comments true, delete dead code

**Rule.** A wrong comment is worse than none. Dead code costs reading time and looks live. Version control keeps history; the source does not need to.

**Dead code (checked with text search; confirm with clangd references before deleting).**

| Symbol | Where | Note |
|---|---|---|
| `loadGltf`, `loadImage`, `extractFilter`, `extractMipmapMode`, `uniqueKey` | `vk_loader.cpp:22-481` | No caller. About 460 lines beside the live `importModel`. |
| `Editor::setupTheme` | `ui.cpp:708`, `ui.h:17` | Only the declaration and definition exist. |
| `Application::resizeRequested` | `application.h:17` | Never read; code writes `engine.resizeRequested`. |
| `DescriptorAllocator::clearDescriptors` | `vk_descriptors.cpp:57` | No caller. |
| `vkutil::transitionImageForTransferSrc` | `vk_images.cpp:66` | No caller (the `Dst` variant is used). |
| Commented-out code | `vk_engine.cpp:1019` (`//.use_default_format_selection()`), `setupTheme` | Delete. |

`shaders/hiz_pyramid_comp.slang` is untracked work in progress (an exercise stub). Note that the CMake glob compiles it and adds it to `runtimeShaderFiles`, so `init()` will refuse to start if its SPIR-V is missing. Keep exercise shaders out of the runtime list until they are wired in.

**Comments that no longer match the code.**

| Where | Comment | Reality |
|---|---|---|
| `vk_engine.cpp:1149-1153` | "one fence to control when the gpu has finished rendering the frame, and 2 semaphores…" | Frames use a timeline semaphore; the only fence created here is the upload fence. |
| `vk_engine.cpp:910` | "supports vulkan 1.2" | The selector requires 1.3. |
| `vk_engine.cpp:1319`, `:1325` | "triangle fragment/vertex shader module" | These are the mesh shaders. |
| `vk_engine.cpp:1352-1353` | "set per-pass in drawGeometry()" | Set in `setOpaqueState`/`setTransparentState`, via `recordMeshPasses`. |
| `vk_engine.cpp:1258` | "COMPUTE PIPELINES" | The block also builds mesh, guide and shadow pipelines. |
| `vk_engine.cpp:1309-1310`, `:578` | "built by the first updateScene" / "The next updateScene rebuilds" | `draw()` calls `rebuildGpuScene`. |
| `vk_engine.cpp:860`, `:77` | `"Example Vulkan Application"`, `"Vulkan Engine"` | Tutorial names. |
| `vk_initializers.h:24` | `/*= VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL*/` | The default no longer exists. |
| `CMakeLists.txt` | `project("vulkan_guide")`, "CMake project for vulkan_guide" | The repo is vk-playground. |
| `shared/CMakeLists.txt` | "Add source to this project's executable." | It is a library. |
| `asset_streamer.h` | "Workers see only the job id" | `runImport` and `decodeTexture` call `vkutil::createBuffer`, `createImage` and `vmaFlushAllocation` on worker threads. This is a threading contract; state exactly what workers may touch. |
| `dds.h:1-2` | "only describes the file layout; the caller keeps the bytes" | `ddsAverageLinearColor(path)` opens and decodes files. |
| `scene_import.h:1-3` | "CPU-only" | Includes `vk_types.h` (Vulkan + VMA). |
| `application.cpp:1-3` | "Created by jpabl on 05/10/2024" | IDE banner; adds nothing. |

**Comments that only repeat the code.** `// grab the instance`, `// initialize the memory allocator`, `// finally build the pipeline`, `//finalize the command buffer`. Delete these, or replace them with the *why* (the repo already does this well in places — copy that style).

**Missing *why* comments.**

- `depthAttachmentInfo` clears depth to `0.f` because of reverse-Z — say so.
- `io.ConfigFlags ^= ImGuiConfigFlags_IsSRGB` (`vk_engine.cpp:1212`) — `^=` toggles; is that the intent, or should it be `&= ~`?
- `io.ConfigFlags |= NoMouse` around `ImViewGuizmo::Rotate` in `orientation_widget.cpp` — why.
- `reserveViewportSize` (`ui.cpp:119`) uses ImGui internals (`DockNodeTreeUpdatePosSize`, `SizeRef`). Name the ImGui version it was written for.

**Exercise.** Delete `loadGltf` and its helpers. Then read `vk_loader.cpp` again and notice how much faster you find `importModel`.

---

## 12. Narrow headers and clear dependencies

**Rule.** A header should include only what its declarations need. Everything else goes in the `.cpp`. Each file should include what it uses directly, not rely on luck.

**Where it breaks.**

- `vk_engine.h` includes about 20 headers (scene, streamer, every pass, profiler, culler). Every file that includes it — `ui.h`, `main.cpp`, `asset_streamer.cpp` — rebuilds when any of them changes, and can reach all of them. After §2, most can become forward declarations or `std::unique_ptr` members.
- `ui.h` includes `vk_engine.h` to declare `handleUi(VulkanEngine*, Camera&)`. Forward-declare both. Also take `VulkanEngine&`: the pointer is never null.
- `main.cpp` includes `vk_engine.h` but only uses `Application`.
- `shared/camera.h` has **no include guard** and includes `SDL_events.h` and the whole `vk_types.h`. Add `#pragma once`; move SDL event handling into an input adapter or forward-declare `union SDL_Event`; include only GLM.
- `vk_types.h` pulls `fmt` into every file only for `VK_CHECK` (§7).
- `model.h` includes `<assimp/scene.h>`; Assimp types leak into every includer. If `Model` becomes private to the importer (§3), this goes away.
- Library implementation macros are scattered:
  - `#define VMA_IMPLEMENTATION` in the middle of `vk_engine.cpp:27`, with `<iostream>` between it and the include.
  - `#define STB_IMAGE_IMPLEMENTATION` in `vk_images.cpp:5`, which never calls stb (the users are `asset_streamer.cpp` and `vk_loader.cpp`).
  - `#define IMVIEWGUIZMO_IMPLEMENTATION` in `orientation_widget.cpp`.
  
  Put all of them in one `src/third_party_impl.cpp`. A reader then knows where to look, and edits to your files do not recompile those libraries.
- Missing direct includes (the code compiles only through other headers): `<cmath>` in `ui.cpp`, `vk_images.cpp`, `vk_resources.cpp`; `<cstring>` in `gpu_scene.cpp`, `upload_batch.cpp`, `vk_loader.cpp`; `<vector>` in `vk_pipelines.h`; GLM headers in `bloom_pass.h`, `rendering_math.h`; `<algorithm>`, `<filesystem>` in `vk_loader.cpp`; `<cctype>` in `asset_streamer.cpp`. Unused: `<deque>` in `vk_descriptors.h`; `<algorithm>`, `<array>`, `<cfloat>` in `orientation_widget.cpp`.
- Helpers with external linkage that should be file-local: `loadImage`, `extractFilter`, `extractMipmapMode`, `uniqueKey` (`vk_loader.cpp`), `static void sortByDrawState` in `gpu_scene.cpp` (the file uses an anonymous namespace elsewhere).
- `importModel` lives in `vk_loader.cpp` and is declared in `vk_loader.h`, while its output type lives in `scene_import.h` with no `.cpp`. Move it to `scene_import.cpp`.
- Production code calls functions in namespace `learning::` (`extractFrustumPlanes`, `computeShadowCascades`). The name made sense for exercises; now it is core math. Rename to `math::` or `rendering::`.
- `vkutil::runtimePath` is not Vulkan code; it does not belong in `vkutil`.
- CMake: the root file adds include dirs to `demo`, which `src/CMakeLists.txt` defines. Move the shader rules to `shaders/CMakeLists.txt` and keep `demo` settings in `src/`. `target_precompile_headers(... PUBLIC ...)` lists `<vector>` twice and forces Vulkan and GLM on every consumer.

**Exercise.** Make `ui.h` and `camera.h` include nothing from the engine. Count how many files stop rebuilding when you touch `vk_engine.h`.

---

## 13. One style, enforced by tools

**Rule.** Style choices matter less than consistency. Let tools enforce them so reviews can focus on design.

**Where it breaks.**

- **Tabs and spaces in the same file.** `vk_engine.cpp` has 501 tab-indented and 526 space-indented lines; `initVulkan` even mixes 4-space and 3-space indents (`:886-903`). Also mixed: `vk_engine.h`, `vk_images.cpp`, `vk_initializers.cpp`, `vk_descriptors.*`, `vk_pipelines.h`, `vk_types.h`, `scene.h`, `application.cpp`. There is no `.clang-format` or `.editorconfig`.
- **Naming.** Locals in snake_case (`window_flags`, `inst_ret`, `pool_info`, `init_info`, `mesh_layout_info`, `debug_messenger`, `data_size`, `new_image`) beside camelCase. Hungarian `bUseValidationLayers`, `bQuit`. Constants as `MAX_GLOBAL_TEXTURES`, `FRAME_OVERLAP`, `kShadowCascadeCount`, `maxMips`, `editorFontFile`. Members with and without a trailing `_` (`device_` in `GpuCuller`, none in `VulkanEngine`), plus `_vertexInputInfo` with a leading underscore, `colorAttachmentformat` with a lowercase `f`, and `using_`. Typos: `deviceAdressInfo` (`upload_batch.cpp:37`), "dialogue", "syncronization". Vague names: `sampl`, `someColor`, `multiplier`, `r` for an object record, `file` for a `LoadedScene`, `overallPath` for a directory.
- **Mixed `GLTF` naming.** `GLTFMaterial` and `GPUGLTFMaterial` describe materials loaded through Assimp from any format. Use `Material` / `GPUMaterial`. `Vertex` lacks the `GPU` prefix its neighbors have; its fields mix `uv_x` and `colorFactors`.
- **Include style.** `<vk_types.h>` and `"vk_types.h"` both appear, sometimes in one file (`gpu_scene.cpp`). Use quotes for project headers, angle brackets for third party.
- **Header guards.** `#pragma once` in most files; `#ifndef` in `ui.h`, `application.h`, `model.h`; none in `camera.h`.
- **C-style casts.** `(SDL_WindowFlags)`, `(void*)&white`, `(GPUSceneData*)`, `(uint32_t)std::ceil(...)`, `(PFN_vkCmdPushDescriptorSetKHR)`, `(size_t)file.tellg()`. Use `static_cast` / `reinterpret_cast` so the risky ones stand out.
- **Uninitialized members.** `VkInstance instance;`, `VkDevice device;`, `VkSwapchainKHR swapchain;` and others in `VulkanEngine`; `EngineStats::frametime`, `triangleCount`, `drawcallCount`, `geometryRecordTime`; `Camera::velocity` and `position`; `MaterialPipeline`; `DescriptorAllocator::pool`; `Node::localTransform` (zero, not identity). Give every member a default (`= VK_NULL_HANDLE`, `{}`, `glm::mat4{1.f}`).
- **Const-correctness.** `UploadBatch::uploadMesh(std::span<uint32_t>, std::span<Vertex>)` and `uploadImage(void*)` do not modify their input — take `std::span<const T>` and `const void*`. `Camera::processSDLEvent(SDL_Event&)` only reads. `drawSelectionOutline` uses `const_cast<ImGuiViewport*>`.
- **No compiler warnings enabled.** No `/W4`, `/permissive-` or similar anywhere in CMake. Warnings would have flagged several items above (signed/unsigned compares, `int i < vector.size()` at `vk_engine.cpp:1073`, unused parameters in `main`).

**Fix.**

1. Add `.clang-format` (start from `BasedOnStyle: LLVM`, `IndentWidth: 4`, `UseTab: Never`, `ColumnLimit: 120`) and `.editorconfig`. Reformat in one commit that changes nothing else, so `git blame` can skip it (`.git-blame-ignore-revs`).
2. Add a CMake interface target:
   ```cmake
   add_library(project_warnings INTERFACE)
   target_compile_options(project_warnings INTERFACE /W4 /permissive- /w14265 /w14296)
   target_link_libraries(demo PRIVATE project_warnings)
   target_link_libraries(vkguide_shared PRIVATE project_warnings)
   ```
   Fix warnings in your code; leave `third_party/` alone.
3. Write a five-line naming rule in `README.md` (types `PascalCase`, functions and variables `camelCase`, constants `kPascalCase`, private members `name_`, macros only for shader-shared values) and follow it in new code.

**Exercise.** Add `.clang-format`, run it on `vk_engine.cpp` only, and review the diff. Decide which rules you like before you format the rest.

---

## 14. Make logic testable

**Rule.** Separate decisions (pure functions of their input) from effects (Vulkan calls, ImGui, file I/O). The pure part can be tested in milliseconds without a GPU.

You already do this for `rendering_math`. Candidates that follow the same pattern:

| Logic | Today | Testable form |
|---|---|---|
| Light scaling | `toGpuLight`, anonymous namespace in `vk_engine.cpp:659` | `shared/lighting.cpp`; test directional/punctual/spot cases |
| Rolling stats | `RollingStat` in `vk_engine.h` | own header; test wraparound and mean/max |
| Texture slot bookkeeping | engine methods | `BindlessTextureTable` with the descriptor write behind a callback |
| Upload budget | inside `recordUploads` | `planGeometryChunk(total, copied, budget)` |
| Emissive light clustering | `generateEmissiveLights`, needs DDS files | take the average-color lookup as a parameter |
| Camera movement | `Camera::processSDLEvent` | store held keys, derive velocity in a pure function (also fixes §15 bug 1) |
| Yaw/pitch ↔ direction | three copies (§8) | one function pair with round-trip tests |
| Gizmo projection fix | inline in `handleUi` | `toImGuizmoProjection(const glm::mat4&)` |

Test harness: `rendering_exercises.cpp` repeats a `checks`/`failures`/`check` lambda per group. A tiny `struct Tally { void record(name, ok); int summarize(); }` removes the copy. Rename the `near` lambda; `windows.h` defines `near` as a macro.

---

## 15. Bugs and risks found while reading

These are not style issues. Each one is a small, separate fix. Verify each before and after with the checks the project defines; the renderer ones need a Debug validation run when you choose to do one.

| # | Where | Problem | Fix |
|---|---|---|---|
| 1 | `camera.cpp:28-39` | Hold W, press and release S: `velocity.z` becomes 0 while W is still held. Same for A/D. | Track held keys; derive velocity from them. |
| 2 | `camera.cpp` mouse look | `pitch` has no clamp; the camera can flip past vertical. | Clamp to a named limit (e.g. ±89°). |
| 3 | `application.cpp:78` | While minimized, `if (freezeRendering) continue;` loops on `SDL_PollEvent` with no wait — one core at 100%. | `SDL_WaitEvent` while frozen. |
| 4 | `vk_descriptors.cpp:54` | `vkCreateDescriptorPool` result ignored. | `VK_CHECK`. |
| 5 | `vk_descriptors.cpp:21-23` | `DescriptorLayoutBuilder::build` ORs stage flags into the stored bindings; a second `build` with different stages keeps the old flags. | Copy bindings, set flags on the copy. |
| 6 | `vk_resources.cpp:52-55` | Depth aspect chosen only for `VK_FORMAT_D32_SFLOAT`; any other depth format gets a color view. | `aspectFor(VkFormat)` covering all depth/stencil formats. |
| 7 | `vk_pipelines.cpp:177-180` | `PipelineBuilder` stores `pColorAttachmentFormats = &colorAttachmentformat`, a pointer into itself. A copied builder points into the old object. | Set the pointer inside `buildPipeline`. |
| 8 | `upload_batch.cpp:98` | `size.depth * size.width * size.height * 4` multiplies `uint32_t` before widening and assumes 4 bytes per texel whatever the format. | Cast to `size_t` first; take a byte count or derive it from the format. |
| 9 | `model.cpp:142-184` | Unnamed lights insert `""` into `lightNames`; the first unnamed node's transform is then used for every unnamed light. | Skip empty names, or match lights to nodes by pointer. |
| 10 | `vk_engine.cpp:878`, `:927`, `:938` | Unchecked `.value()` on vk-bootstrap results: a machine without a suitable GPU gets an unclear crash. | Check and throw with `error().message()`. |
| 11 | `asset_streamer.cpp` `recordUploads` | `if (found == jobs.end()) continue;` drops a result whose staging bytes stay counted. Probably unreachable today `[INFERENCE]`. | Assert, or release the bytes. |
| 12 | `asset_streamer.h` | Comment says workers see only the job id; they create VMA buffers and images. VMA is thread-safe by default, but the contract should be written correctly. | Fix the comment; list what workers may touch. |
| 13 | `vk_engine.cpp:1212` | `io.ConfigFlags ^= ImGuiConfigFlags_IsSRGB` toggles the flag rather than clearing or setting it. | Use `&= ~` or `|=` to state the intent. |
| 14 | `bloom_pass.cpp:147` | Loop wraps around if `mipCount_` is ever 0. | Plain loop (§10). |

---

## 16. File-by-file checklist

Use this when you open a file. Items refer back to the sections above.

**`src/vk_engine.h` / `.cpp`** — extract `Swapchain`, `BindlessTextureTable`, `DefaultResources`, `TonemapPass`, `EditorImGui` (§2); `SwapchainImage` struct (§3); `setPresentMode`, `onWindowResized` (§4); teardown order (§5); check all setup results (§7); bindings, workgroup size, `getCurrentFrame` (§8); named window/clear constants (§9); split `initVulkan` (§10); stale comments, commented-out code (§11); move `VMA_IMPLEMENTATION`, trim includes, move `RollingStat` (§12); one indent style, default member values, no C casts (§13). Also: `initDefaultData` repeats the 1×1 upload five times — use `uploadSolidColor(glm::vec4)`; `addGlobalTexture` and `reserveGlobalTexture` repeat the capacity check and the write loop; the `VkSemaphoreWaitInfo` block appears in `beginFrame` and `resizeSwapchain` — write `waitTimeline(value)`; `createSwapchain` and `resizeSwapchain` repeat the minimized/drawable-size test — write `windowHasDrawableArea()`. `frameNumber` is `int`; use `uint64_t`.

**`src/app/ui.cpp` / `ui.h`** — split `handleUi`; move the file-scope `EditorState state` into an `EditorUi` class owned by `Application` (§2); panel names, gizmo table, tonemap names, culling-mode table (§8); magic numbers (§9); `drawLights` split (§10); delete `setupTheme` (§11); forward-declare in `ui.h`, take `VulkanEngine&`, move `openFileDialog` to `file_dialog.{h,cpp}` returning `std::optional<std::filesystem::path>` (§12); `find_if` instead of loop-and-break in `drawFiles`; `pickNodeAtMouse` scans every scene and node to find a file — build a `Node* → file` map once in `syncFiles`; `syncFiles` also changes the selection, so rename it or document the side effect.

**`src/app/application.*`, `src/main.cpp`** — RAII (§5); delete `resizeRequested`, make members private; check `NFD_Init`; split `run` (§10); wait while minimized (§15); drop unused `vk_engine.h` include and `argc/argv`.

**`src/app/transform_gizmo.*`** — `ViewportState` struct, RAII ID guard, private `operation`/`localSpace` with setters (§4, §10); rename `using_` to `dragging_`; comment the exact float compare `manipulatedWorld == pivotWorld` ("no drag this frame").

**`src/app/orientation_widget.*`** — move file-level `capturesMouse`/`ownsPress` into an `OrientationWidget` class, same shape as `TransformGizmo` (§2); split the function (§10); set ImViewGuizmo style once, not every frame; one yaw/pitch convention (§8).

**`src/app/scene_picking.*`** — good header comments (§1). Rename `exit` (shadows the C function) to `tExit`; check finiteness per component (§8); `LocalBox{center, halfExtents}` vs `Bounds{origin, extents}` — one name for one concept.

**`shared/camera.*`** — include guard, default member values, narrower includes (§12, §13); held-key tracking and pitch clamp (§15); own FOV/near/far (§8).

**`src/vk_loader.*`** — delete `loadGltf` and helpers (§11); split `importModel`, move it to `scene_import.cpp` (§10, §12); enum texture roles (§6); `packCell`, `maxComponent`, move clusters with `std::move` instead of copying them (§9, §8).

**`src/model/*`** — `Model` constructor does all I/O and reports failure through a public `bool loaded`; prefer `static std::optional<Model> load(path)` (§7); `overallPath` → `std::filesystem::path directory`; `std::string typeName` by value → enum (§6); unnamed-light bug (§15).

**`src/scene.*`, `src/scene_import.h`** — `LoadedScene` stores GPU resources in string-keyed maps with synthetic keys (`"material"+i`) that nothing looks up; use vectors (§6); `for (auto c : children)` copies `shared_ptr` — use `const auto&`; stray `;` after `~LoadedScene() { clearAll(); };`; `Node` transforms default to zero.

**`src/asset_streamer.*`** — `LoadPhase` enum (§6); split `onImported`, `recordUploads` (§10); `unique_ptr` for stb pixels (§5); one staging helper `createStagingBuffer(allocator, bytes)` for the six copies in `asset_streamer.cpp` and `upload_batch.cpp`; read DDS files once instead of header-then-seek-then-reread; take `retireValue` as a parameter rather than reading `engine->timelineValue`.

**`src/upload_batch.*`** — `const` spans (§13); size math (§15); `submitAndWait` is public but uploads after it record into an ended buffer — assert, or make the finish step the destructor's job.

**`src/model/dds.*`** — good parser (§1); split `ddsAverageLinearColor`; name DX10 offsets like the others; return `glm::vec3` instead of `std::array<float, 3>`.

**`shared/vk_types.h`** — `VK_CHECK` rewrite (§7); single `reset()` in RAII types (§5); defaults for `MaterialPipeline` (§13).

**`shared/vk_deletion_queue.*`** — document the global, `std::variant` entry, designated initializers, `deferDestroyImageView` (§5, §6).

**`shared/vk_descriptors.*`** — `VK_CHECK` on pool creation, `build` side effect (§15); `std::span<const PoolSizeRatio>`; reset `pool` after destroy; drop `<deque>`; comment why every pool is update-after-bind.

**`shared/vk_images.*`** — `SyncScope` for `transitionImage` (§10); optional mip range; shared `blitRegion` helper for `copyImageToImage` and `generateMipmaps`; move `STB_IMAGE_IMPLEMENTATION` (§12); delete `transitionImageForTransferSrc` (§11).

**`shared/vk_initializers.*`** — stale default comment (§11); `renderingInfo` hard-codes one color attachment, so `ShadowPass` builds its own — take a span; `semaphoreSubmitInfo` sets `value = 1` without saying it is ignored for binary semaphores.

**`shared/vk_pipelines.*`** — one error style (§7); private fields or a config struct instead of public `pipelineLayout`; self-pointer (§15); `std::size(state)`; shared code in `enableBlending*` and `enable/disableDepthTest`; `setPolygonMode` hides a `lineWidth` side effect.

**`shared/vk_resources.*`** — merge `createImage(bool mipmapped)` and `createImageWithMips(count)` into one function taking a mip count; `aspectFor` (§15); `applyAnisotropy` silently does nothing unless the filter is linear — say so in the name or a comment.

**`src/bloom_pass.*`, `src/shadow_pass.*`, `src/gpu_culler.*`, `src/gpu_scene.*`, `src/gpu_profiler.*`, `src/cpu_draw_list.*`** — good isolation (§1). Common items: one teardown verb (§5); workgroup constants (§8); hidden order rules (`ShadowPass::record` needs `update` first; `GpuCuller::record` needs `prepare` first) — make the first call return a value the second takes, or assert; `GpuScene::sortFarToNear` recomputes world centers that `worldBounds.center` already stores; `GpuProfiler::FramePassCount = (uint32_t)GpuPass::CullDispatch` relies on enum order — add an explicit `Count` and comment; `NodeObjectRange{first, count}` vs `GpuDrawRun{start, length}` — one naming for ranges; `CpuDrawList` and `GpuCuller` both do visibility and transparent sorting — fine as two strategies, but name the shared contract.

**`shaders/`** — bindings, group sizes, alpha cutoff, guide constants into `gpu_shared.h` (§8); `objects` binding and object fetch repeated in `basic.slang` and `shadow.slang` — move to the bindings file with `fetchObject(id)`; `basic.slang` repeats the light loop in the PBR and legacy branches — `accumulateLights(...)`; rename `someColor`, `Nl`; `input_structures.slang` holds bindings, not structures — `scene_bindings.slang`; `editor_grid.slang` calls `clipAxis` six times — loop over a plane array.

**CMake** — one `add_slang_stage()` function instead of three copied `add_custom_command` blocks; detect stages by explicit list or file suffix, not by searching the source for `"vertexMain"` (a comment would trigger it); remove `message(STATUS "BUILDING SHADER")` from the loop; warnings target (§13); one `cxx_std_20` feature instead of three `set_property` calls; fix template comments (§11).

---

## 17. A safe order for the work

Each step is small, keeps behavior, and teaches one rule. Build after each step; run the renderer checks you normally use when a step touches rendering.

| Step | Change | Rule | Risk |
|---|---|---|---|
| 1 | `.clang-format`, `.editorconfig`, reformat in one commit | §13 | None (formatting only) |
| 2 | `/W4 /permissive-` target; fix warnings in your code | §13 | Low |
| 3 | Delete dead code and stale comments (§11) | §11 | Low; confirm callers with clangd first |
| 4 | Fix the bugs in §15 one commit each | — | Low each |
| 5 | `camera.h` guard + defaults; `Application` RAII | §5, §12 | Low |
| 6 | Workgroup/binding constants in `gpu_shared.h` | §8 | Low; needs shader rebuild |
| 7 | One error policy; `VK_CHECK` rewrite; check setup results | §7 | Low |
| 8 | `setPresentMode`, `onWindowResized`, transform setter | §4 | Low |
| 9 | Enum texture roles, `std::optional` slots, `LoadPhase` | §6 | Medium; touches import path |
| 10 | Extract `BindlessTextureTable`, then `Swapchain`, then `DefaultResources` | §2, §3 | Medium; one type per commit |
| 11 | Split long functions (§10), starting with `handleUi` | §10 | Low–medium |
| 12 | `EditorUi` and `OrientationWidget` classes replace file-scope state | §2 | Medium |
| 13 | Trim `vk_engine.h` includes; move library implementations | §12 | Low; build time drops |
| 14 | Pull pure logic into tested functions (§14) | §14 | Low |

**One habit to take from this.** Before you add code to a file, ask: "What is this file's one job, and does this belong to it?" If the answer is no, the new code tells you which type is missing.
