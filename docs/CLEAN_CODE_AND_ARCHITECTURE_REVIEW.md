# Clean Code & Architecture Review — `vk-playground`

> **Purpose:** A deep, learning-oriented review of the entire `vk-playground` codebase (`src/`, `shared/`, `shaders/`). Every recommendation explains *the software design principle behind it*, *exact locations in your code*, *why it matters as a codebase grows*, and *concrete before/after patterns* you can apply and reuse in future projects.

---

## Executive Summary & Top 5 Takeaways

First, the big picture: **this is already a well-engineered learning renderer.** You can clearly see the codebase evolving from its `vkguide.dev` roots toward a clean, modern C++20/Vulkan 1.3 architecture. Newer modules (`ShadowPass`, `BloomPass`, `GpuScene`, `GpuCuller`, `SceneImport`, `AssetStreamer`, `scene_picking.cpp`, `rendering_math.cpp`) show strong engineering instincts—narrow dependencies, clear comments explaining *why* (not *what*), and compile-time ABI assertions.

Most of the readability and maintainability friction in the repo comes from **unfinished transitions between the old tutorial structure and your newer architecture**. Specifically, the five highest-leverage lessons in this codebase are:

1. **Finish breaking up the God Object (`VulkanEngine`) and invert the UI dependency.** `VulkanEngine` (~1,520 lines, ~40 public fields) still owns windowing, Vulkan device setup, swapchain management, bindless textures, default assets, tonemapping, ImGui, and the frame loop—and directly calls into `Editor::handleUi()`, creating a circular dependency with `src/app/ui.cpp`.
2. **Eliminate parallel legacy paths and duplicate representations.** ~480 lines of dead `loadGltf()` code sit next to `importModel()`, and `Model` duplicates `SceneImport` 1:1 via stringly-typed texture tags (`"texture_diffuse"`).
3. **Make hidden state, invariants, and lifetimes explicit.** File-scope globals (`ui.cpp`, `orientation_widget.cpp`), non-slot-scoped mutable state (`GpuCuller`), aliased scratch buffers (`ShadowPass` → `CpuDrawList`), and a global `DeletionQueue` pointer create invisible ordering rules.
4. **Make illegal states unrepresentable and unify conventions.** Replace 3-way implicit unions (`TextureRequest`), unnecessary RTTI (`MeshNode`), unused string-keyed maps (`LoadedScene`), 5 different teardown verbs (`cleanup`/`destroy`/`release`/`shutdown`/`clearResources`), and 4 different error/logging mechanisms with consistent idioms.
5. **Keep one Single Source of Truth across the CPU–GPU boundary.** `shaders/gpu_shared.h` is already a great pattern—finish moving the remaining push constants, bindings, workgroup sizes, and `static_assert`s into it, and remove dead exercise shaders from the runtime build.

---

## Part 1: What You're Already Doing Well (Patterns to Keep)

Before fixing anything, recognize the patterns in your codebase that are already strong—**these are the models to copy when refactoring the older code:**

| Pattern | Where | Why It's Great |
|---|---|---|
| **Engine-decoupled render passes** | `src/shadow_pass.*`, `src/bloom_pass.*`, `src/gpu_scene.*`, `src/gpu_culler.*` | None of these `#include "vk_engine.h"` or hold a `VulkanEngine*`. They take explicit handles and `const Settings&` structs. |
| **Pure-math, testable seams** | `shared/rendering_math.*`, `src/app/scene_picking.*` | Zero Vulkan/global state, minimal headers via forward declarations, clear coordinate/reversed-Z doc comments, `std::optional` returns. |
| **CPU-only import boundary** | `src/scene_import.h` | Decouples file parsing from Vulkan resource creation so background threads stay clean and testable. |
| **Shared CPU/GPU ABI header** | `shaders/gpu_shared.h` | `GPU_BUFFER_PTR(T)` + `static_assert(sizeof(...))` + `offsetof(...)` catches struct-layout bugs at compile time instead of causing visual corruption. |
| **Backpressured async streaming** | `src/asset_streamer.cpp` | 512 MiB staging budget with `liveStaging == 0` deadlock escape hatch, 32 MiB/frame upload chunking, and placeholder texture retargeting. |
| **"Why" comments on barriers** | `src/gpu_scene.cpp`, `src/gpu_culler.cpp`, `src/shadow_pass.cpp` | Comments explain *what* producer/consumer hazard each barrier synchronizes, rather than repeating the Vulkan enum names. |
| **Numerical rigor in UI tools** | `src/app/transform_gizmo.cpp` | Double-precision determinant check for parent inversion, full affine matrix preservation (no lossy TRS decompose), NaN/Inf guards. |

---

## Part 2: High-Level Architecture & Dependency Boundaries

### 2.1 Breaking Up the `VulkanEngine` God Object
- **Principle:** *Single Responsibility Principle (SRP) & Cohesion.* A class should have one reason to change, and its fields should all be used together.
- **Where:** `src/vk_engine.h` (345 lines, ~40 public members), `src/vk_engine.cpp` (1,520 lines).
- **What's happening:** `VulkanEngine` currently acts as **eight distinct subsystems** in one class:
  1. SDL window & DPI initialization (`init`, `window`, `windowExtent`).
  2. Vulkan instance / physical device / logical device / VMA context (`initVulkan`, `cleanup`).
  3. Swapchain & presentation retirement (`initSwapchain`, `createSwapchain`, `destroySwapchain`, `resizeSwapchain`, `swapchainImages`, `swapchainRenderSemaphores`, `swapchainPresentFences`, `swapchainPresentPending`, `presentMode`).
  4. Bindless texture descriptor table (`globalTextureCount`, `globalTextureSlots`, `pendingTextureWrites`, `addGlobalTexture`, `reserveGlobalTexture`, `retargetGlobalTexture`, `forgetGlobalTexture`, `forgetGlobalSampler`).
  5. Default fallback assets (`whiteImage`, `blackImage`, `greyImage`, `errorCheckerboardImage`, `flatNormalImage`, `neutralOrmImage`, `defaultSamplerLinear`, `defaultSamplerNearest`).
  6. Tonemap / post-process pass (`postProcessingImage`, `postProcessPipeline`, `postProcessPipelineLayout`, `postProcessImageLayout`, `initPostProcessPipeline`, `recordTonemapPass`) — notice `ShadowPass`, `BloomPass`, and `EditorGuides` were already extracted, leaving tonemapping as the odd one out!
  7. ImGui backend host (`initImGui`, `handleImGui`, `recordUiPass`, `imguiPool`).
  8. Frame loop, scene registry, and lighting coordinator (`run`, `draw`, `updateScene`, `gatherLights`, `loadedScenes`).
- **Why it hurts:**
  - Every file that needs *one* thing (e.g. `MeshPipelines::buildPipelines(VulkanEngine*)` at `vk_engine.cpp:1315`, `AssetStreamer::init(VulkanEngine*)`, `Editor::handleUi(VulkanEngine*, Camera&)`) gets access to *everything*.
  - `cleanup()` (`vk_engine.cpp:155-228`) has to manually orchestrate the exact destruction order of 25+ raw handles across all 8 responsibilities.
  - Adding a feature means scrolling through a 1,500-line file to figure out where state lives.
- **How to refactor (incrementally, one extraction per commit):**
  1. Extract `TonemapPass` (mirroring `BloomPass` — owns its pipeline, layout, descriptor layout, and `record()`).
  2. Extract `BindlessTextureTable` (owns `globalTextureSlots`, `pendingTextureWrites`, and—bonus!—a **free list** so reloading scenes doesn't leak slots until hitting `MAX_GLOBAL_TEXTURES = 4096` and calling `abort()` at `vk_engine.cpp:1463-1466`).
  3. Extract `Swapchain` (owns `swapchain`, image views, render semaphores, present fences, `create`/`destroy`/`resize`/`acquire`/`present`).
  4. Extract `DefaultResources` (owns the 6 fallback 1×1/16×16 images and 2 default samplers).
  5. Extract `VulkanContext` (owns `instance`, `debugMessenger`, `surface`, `physicalDevice`, `device`, `graphicsQueue`, `allocator`).
  6. Change `MeshPipelines::buildPipelines(VulkanEngine*)` to `MeshPipelines::init(VkDevice, VkDescriptorSetLayout, VkFormat colorFormat, VkFormat depthFormat)`—matching `EditorGuides::init()` (`vk_engine.cpp:1263`).
  7. Move `RollingStat` (`vk_engine.h:55-84`) out of `vk_engine.h` into a small `shared/rolling_stat.h` (or alongside `EngineStats`).

### 2.2 Breaking the Circular Dependency: `Application` → `VulkanEngine` → `Editor` → `VulkanEngine`
- **Principle:** *Acyclic Dependencies Principle & Dependency Inversion.* Lower-level modules (the renderer) should never know about higher-level modules (the editor UI).
- **Where:** `src/app/application.cpp:64,81`, `src/vk_engine.cpp:31,1409`, `src/app/ui.h:11,15`, `src/app/ui.cpp:573`.
- **What's happening:**
  ```
  Application ──► VulkanEngine ──► Editor::handleUi()
       │                                  │
       └──────────► Editor::capturesPointer()
                                          ▼
                                    VulkanEngine* (mutates ~15 public fields)
  ```
  `vk_engine.cpp` includes `"app/ui.h"` and calls `Editor::handleUi(this, camera)` inside `VulkanEngine::handleImGui()`.
- **Why it hurts:** You cannot reuse, unit-test, or run `VulkanEngine` in a headless/benchmark mode without linking the entire editor UI. And `Application` has to query `Editor::capturesPointer()` through a global function while `VulkanEngine` drives `Editor::handleUi()`—splitting UI lifecycle across two owners.
- **How to refactor:** Have `Application` own an `EditorUi` instance and pass a callback to `VulkanEngine`:
  ```cpp
  // In VulkanEngine:
  template <typename UiCallback>
  void renderFrame(const Camera& camera, UiCallback&& buildUi);

  // In Application::run():
  engine.renderFrame(mainCamera, [&] {
      editorUi.draw(engine, mainCamera);
  });
  ```
  Now `vk_engine.cpp` has **zero** `#include "app/ui.h"`—the dependency arrow points strictly one way: `Application` → `{VulkanEngine, EditorUi}`.

### 2.3 Narrowing the Surface Between UI and `VulkanEngine`
- **Principle:** *Law of Demeter / Encapsulation.* Callers should ask an object to do work (or read a focused view), not reach into its internal flags.
- **Where:** `src/app/ui.cpp` lines `86-98`, `292-312`, `352-355`, `376-384`, `394-409`, `478-482`, `576-610`, `687-699`.
- **What's happening:** `ui.cpp` directly mutates `engine.presentMode`, sets `engine.resizeRequested = true` (`ui.cpp:355`), reads `engine.geometryRecordMode`, `engine.sceneData.proj`, `engine.gpuProfiler`, `engine.assetStreamer`, `engine.loadedScenes`, etc.
- **Why it hurts:** Changing how `presentMode` triggers a resize or how `sceneData` is stored breaks UI code. Also, `ui.cpp:691-695` duplicates Vulkan's Y-flipped projection-matrix convention (`proj[1][1] *= -1`).
- **How to refactor:** Make `VulkanEngine`'s internal fields `private` and expose intentional methods/accessors:
  - `void setPresentMode(VkPresentModeKHR mode);` (internally sets `resizeRequested = true` when changed)
  - `glm::mat4 projectionMatrix() const;` (or a helper `vulkanToImGuizmoProjection(const glm::mat4&)`)
  - `RenderSettings& settings();` (grouping `lighting`, `shadows`, `post`, `cullMode`, `editorGuides`)
  - `const EngineStats& stats() const;`

### 2.4 Eliminating File-Scope Mutable Globals in `src/app/`
- **Principle:** *Explicit Ownership over Hidden Global State.*
- **Where:**
  - `src/app/ui.cpp:81`: `EditorState state;` in anonymous namespace.
  - `src/app/orientation_widget.cpp:15-16`: `bool capturesMouse = false; bool ownsPress = false;` in anonymous namespace.
- **Notice the contrast:** You already made `TransformGizmo` (`src/app/transform_gizmo.h:13`) a clean class! Bringing `EditorUi` and `OrientationWidget` to the same pattern eliminates stale state on restart, makes lifetimes obvious, and removes implicit call-order dependencies between `Application::run()` and `Editor::handleUi()`.

---

## Part 3: Asset Pipeline & Data Modeling

### 3.1 Retire or Unify the Dead 480-Line `loadGltf()` Path
- **Principle:** *Don't Keep Dead Parallel Implementations (DRY + YAGNI).*
- **Where:** `src/vk_loader.h:15`, `src/vk_loader.cpp:31-481` (`loadImage`, `extractFilter`, `extractMipmapMode`, `loadGltf`).
- **What's happening:** `loadGltf()` is **never called anywhere** in `src/` or `shared/`. Yet it makes up ~75% of `vk_loader.cpp`, pulls `<fastgltf/*>`, `UploadBatch`, and `VulkanEngine` into a file whose active half (`importModel`) is pure CPU-only Assimp conversion, and has diverged in features from `importModel` + `AssetStreamer`:
  - `loadGltf`: supports transparency, vertex colors, custom samplers, multi-level hierarchies; lacks DDS, PBR maps, lights, `unitsPerMeter`, and async streaming.
  - `importModel` + `AssetStreamer`: supports async streaming, DDS, full PBR + emissive maps, lights, `unitsPerMeter`; hardcodes `MaterialPass::MainColor` / `opaquePipeline` (`asset_streamer.cpp:363-364`) and flattens node hierarchies (`model.cpp:138-166`).
- **How to refactor:** Choose one clear path:
  - **Option A (Simplest):** Delete `loadGltf()` and its fastgltf helpers if Assimp is your unified importer (and remove unused `fastgltf` from `CMakeLists.txt`/`vcpkg.json`).
  - **Option B (Best of both worlds):** Convert `loadGltf` into a pure CPU function `std::optional<SceneImport> importGltf(const std::filesystem::path&)` so **both** fastgltf and Assimp produce a `SceneImport` and feed the single `AssetStreamer` pipeline.

### 3.2 Remove the Redundant `Model` Intermediate Layer & Stringly-Typed Textures
- **Principle:** *Avoid Double-Mapping & Stringly-Typed APIs.*
- **Where:** `src/model/model.h:21-62`, `src/model/model.cpp:217-228`, `src/vk_loader.cpp:585-724`.
- **What's happening:**
  1. `Model` (`Mesh`, `MeshInstance`, `TextureRef`, `MaterialInfo`) mirrors `SceneImport` (`MeshImport`, `InstanceImport`, `TextureRequest`, `MaterialImport`) almost 1:1. `importModel()` copies/moves every vertex, index, texture, instance, and light a second time.
  2. `Model::populateTextures()` (`model.cpp:217-228`) converts Assimp's typed `aiTextureType` enum into raw strings (`"texture_diffuse"`, `"texture_specular"`, `"texture_height"`), and `importModel()` (`vk_loader.cpp:666-680`) parses those strings back with an `if / else if` chain! Meanwhile `"texture_height"` (`model.cpp:222`) is populated and never read anywhere.
- **How to refactor:** Replace `Model` with a direct free function `std::optional<SceneImport> importAssimpScene(const std::filesystem::path& filePath)` that maps `aiTextureType` directly to `MaterialImport` fields. Also fix `bindTexture` (`vk_loader.cpp:636-656`) to deduplicate by `(textureIndex, srgb)` instead of `textureIndex` alone—otherwise a texture referenced as both sRGB and linear silently gets the wrong format.

### 3.3 Simplify `Scene` Data Structures: Drop Unnecessary RTTI and Unused Maps
- **Principle:** *Prefer Composition Over Inheritance; Choose the Right Container for Actual Access Patterns.*
- **Where:** `src/scene.h:37-95`, `src/asset_streamer.cpp:367,392,402`.
- **Three concrete cleanups:**
  1. **Remove `MeshNode` polymorphism & `dynamic_cast`:** `Node` (`scene.h:58-81`) has no virtual methods except `virtual ~Node() = default;`, existing solely so `gpu_scene.cpp:25`, `scene_picking.cpp:70`, and `ui.cpp:273` can `dynamic_cast<const MeshNode*>(&node)`. Moving `std::shared_ptr<MeshAsset> mesh;` directly onto `Node` (null for transform-only nodes) eliminates the subclass, vtable, and all three `dynamic_cast`s.
  2. **Replace unused `unordered_map<string, ...>` in `LoadedScene` with `std::vector`:** `LoadedScene::meshes`, `nodes`, `materials`, and `images` (`scene.h:92-95`) are **never looked up by key**—only iterated or `.size()`-queried. `AssetStreamer::onImported` even invents fake keys (`"material0"`, `"node0"`, `name + "_0"`). Storing `std::vector` (with `std::string name;` on the structs) removes hash overhead, synthetic-key hacks, and random iteration order in the UI.
  3. **Remove `struct GLTFMaterial { MaterialInstance data; };`** (`scene.h:37-39`): A single-field wrapper with legacy `GLTF` naming used for Assimp/FBX scenes too. Use `MaterialInstance` directly (or rename `GPUGLTFMaterial` → `GPUMaterial` across `gpu_shared.h`).
  4. **Default-initialize POD fields** in `Bounds`, `GeoSurface`, `Node::localTransform`/`worldTransform` (`scene.h:14-18, 41-46, 64-65`) and change `for (auto c : children)` (`scene.h:70`) to `for (const auto& c : children)` to avoid atomic refcount churn.

### 3.4 Make Illegal States Unrepresentable with `std::variant`
- **Principle:** *Parse, Don't Validate / Make Illegal States Unrepresentable.*
- **Where:** `src/scene_import.h:16-24` (`TextureRequest`), `src/asset_streamer.cpp:253-263`.
- **What's happening:** `TextureRequest` holds `filePath`, `encoded`, and `rgba` + `rgbaWidth`/`rgbaHeight` simultaneously. Only one should be populated, enforced solely by `if (!request.rgba.empty()) ... else if (!request.encoded.empty()) ...` (and requires `const_cast<unsigned char*>(request.rgba.data())` at `asset_streamer.cpp:259`).
- **How to refactor:**
  ```cpp
  struct FileTextureSource    { std::filesystem::path path; };
  struct EncodedTextureSource { std::vector<uint8_t> bytes; };
  struct RawRgbaTextureSource { std::vector<uint8_t> pixels; uint32_t width = 0; uint32_t height = 0; };

  struct TextureRequest {
      std::variant<FileTextureSource, EncodedTextureSource, RawRgbaTextureSource> source;
      bool srgb = false;
  };
  ```
  Now invalid combinations cannot even be constructed, and `decodeTexture` dispatches cleanly with `std::visit`. Similarly, in `MaterialImport` (`scene_import.h:26-35`), replace `-1` sentinel `int`s with `std::optional<uint32_t>` (matching `uint32_t` used on `SurfaceImport::material`).

---

## Part 4: Render Passes, Hidden State & Temporal Coupling

### 4.1 Untangle `ShadowPass` from `CpuDrawList` Scratch-Buffer Aliasing
- **Principle:** *No Hidden Shared Mutable State Between Passes.*
- **Where:** `src/shadow_pass.h:51`, `src/shadow_pass.cpp:149`, `src/cpu_draw_list.h:23,29`, `src/cpu_draw_list.cpp:28,34-38`.
- **What's happening:** `ShadowPass::record()` takes `CpuDrawList&` only to call `prepareOpaqueCasters()`. Inside `CpuDrawList`, `prepareOpaqueCasters()` overwrites `visibleOpaqueIds_`—the exact same vector returned as a `std::span` by `prepareFrustumCulled()`. If the main pass ever prepares its draw list before `ShadowPass::record()`, its span is silently corrupted.
- **Also in `ShadowPass::update()` (`src/shadow_pass.cpp:78-84`):** Scene bounds are computed over *all* `scene.objects()` including transparent objects, even though `ShadowPass::record()` only draws `scene.opaqueIds()`. Large transparent objects unnecessarily inflate `sceneRadius` and hurt shadow texel density.
- **How to refactor:** Extract `filterVisible()` from `cpu_draw_list.cpp:5` into a small shared helper, give `ShadowPass` its own private `std::vector<uint32_t> casterIds_`, remove `CpuDrawList&` from `ShadowPass::record()`, and loop over `scene.opaqueIds()` in `ShadowPass::update()`.

### 4.2 Fix Temporal Coupling & Pass Asymmetry in `GpuCuller`
- **Principle:** *Explicit Data Flow Over Temporal Coupling.*
- **Where:** `src/gpu_culler.h:18,41-52,93-94`, `src/gpu_culler.cpp:3,92-117,136-138,166-176`.
- **Two issues:**
  1. **Non-slot-scoped mutable state:** `transparentSortKeys_` and `transparentRuns_` are single member vectors on `GpuCuller`, yet `record()` implicitly reads `transparentSortKeys_.size()` and `drawTransparent()` reads `transparentRuns_` populated by an earlier `prepare(slot, ...)`. Calling `record()` without `prepare()` for the same slot uses stale state, and `record()` assumes `!scene.empty()` without checking or asserting.
     - *Fix:* Store `transparentRuns_` and `transparentCount` inside `Frame` (per-slot) or return a lightweight `PreparedCullWork` value from `prepare()`, and guard `record()` with `if (workItems == 0) return;`.
  2. **Profiler coupling:** `GpuCuller` is the *only* pass that directly depends on `GpuProfiler` (`gpu_culler.cpp:136-138`); every other pass is profiled externally by `VulkanEngine`. Keep pass boundaries symmetric by profiling externally (or passing an optional lightweight scope callback if only `vkCmdDispatch` should be timed).

### 4.3 Replace Brittle Index/Enum Assumptions in `GpuProfiler`
- **Principle:** *Colocate Related Metadata so It Can't Drift.*
- **Where:** `src/gpu_profiler.h:8,32-33`, `src/gpu_profiler.cpp:51-52,63-75,104-112,135-139`.
- **What's happening:**
  - `FramePassCount = (uint32_t)GpuPass::CullDispatch` silently assumes `CullDispatch` is always the exact divider between frame passes and sub-passes.
  - `totalMs` assumes `data[0]` is always the first pass start and `data[2 * FramePassCount - 1]` is always the last pass end.
  - `colors[PassCount][4]` (`gpu_profiler.cpp:104-112`) is a parallel raw array with no compile-time link to `GpuPass` enumerators.
  - The EMA smoothing formula (`0.9f * prev + 0.1f * sample`) is copy-pasted 3 times (`lines 65, 68, 71`).
- **How to refactor:** Define a single `constexpr std::array<PassMeta, PassCount>` table containing `{ GpuPass id, const char* name, std::array<float, 4> color, bool isFramePass }`, extract `smoothEma(float prev, float sample)`, and use `static_cast` instead of C-style casts.

### 4.4 Consistent Settings Pattern & Minor Pass Cleanups
- **`EditorGuides` (`src/editor_guides.h:8-9`):** Holds public `bool showGrid; bool showAxes;` directly, whereas `ShadowPass` and `BloomPass` take `const ShadowSettings&` / `const BloomSettings&`. Introducing `EditorGuideSettings` makes all passes follow one predictable pattern. Also remove dead static state calls (`setCullMode`, `enableDepthTest` at `editor_guides.cpp:38,41`) that are immediately overridden by dynamic state in `draw()`.
- **`DistanceKeys` (`src/gpu_scene.h:56`):** `std::pair<float, uint32_t>` forces readers to remember `.first` vs `.second`. Replace with `struct DistanceKey { float distanceSq; uint32_t objectId; };`.
- **`ShadowPass::record()` (`src/shadow_pass.cpp:150-158`):** Manually reimplements `lastIndexBuffer` tracking instead of reusing `SurfaceBinder` (or a small helper). And remove the caller-specific comment (`"The editor guide pipeline"`) from generic `SurfaceBinder::invalidatePipeline()` (`src/surface_binder.h:27-30`).
- **`BloomPass` (`src/bloom_pass.cpp:86-98, 108-150`):** Unify `allocatedExtent` (bit-shift) and `validExtent` (`for` loop `/= 2`) onto one helper, and guard `record()`/`uvPerTexel()` against `mipCount_ == 0` (otherwise `mipCount_ - 1` underflows to `UINT32_MAX` at line 147).

---

## Part 5: Shader–CPU Contract & Single Source of Truth

### 5.1 Remove Dead Exercise Shader from Runtime Build & Startup Checks
- **Where:** `shaders/hiz_pyramid_comp.slang:1-58`, `CMakeLists.txt:33-57,99-108`.
- **What's happening:** `hiz_pyramid_comp.slang` is an unfinished exercise (`// Your code:` at line 40) that is never loaded by `src/`. Because `CMakeLists.txt` globs `shaders/*.slang` and generates `runtimeShaderFiles[]` from every compiled SPIR-V, it is still compiled, packaged, and verified at application startup.
- **How to refactor:** Move it to `exercises/` (or exclude unfinished shaders from the runtime glob) until Hi-Z occlusion culling is wired into the renderer.

### 5.2 Complete the Single Source of Truth in `shaders/gpu_shared.h`
- **Principle:** *Every constant or struct shared between CPU and GPU should be defined in exactly one place.*
- **Where:**
  - `GuidePushConstants` (`src/editor_guides.cpp:8-12`) is manually duplicated as `GuideConstants` (`shaders/editor_grid.slang:3-6`).
  - `GPUCullStats` is in `shared/vk_types.h:133-136` (C++ only) while `shaders/frustum_cull_comp.slang:24,100-101` indexes `cullStats[0]` and `cullStats[1]` with magic numbers.
  - `static_assert`s are split between `shaders/gpu_shared.h:200-255` and `shared/vk_types.h:127-138`.
  - Binding numbers and workgroup sizes are shared for culling (`CULL_BINDING_*`, `CULL_WORKGROUP_SIZE`), but hardcoded in both C++ and Slang for Bloom (`0, 1`, `8×8` in `bloom_pass.cpp` and `bloom_comp.slang`) and Post-Process (`0, 1, 2`, `16×16` in `vk_engine.cpp` and `post_process_comp.slang`).
  - `GLOBAL_BINDING_OBJECTS` is duplicated in `basic.slang:3` and `shadow.slang:3` instead of living in `input_structures.slang`.
  - `SHADOW_CASCADE_COUNT` (`gpu_shared.h:112`) is assumed to be `3` in `basic.slang:72-88` and `GPUSceneData` (`GPU_INT3`, `GPU_FLOAT4`); add `static_assert(SHADOW_CASCADE_COUNT == 3)` (and `static_assert(learning::kShadowCascadeCount == SHADOW_CASCADE_COUNT)`) so they can never drift silently.

### 5.3 Shader Readability & Lighting Bug Fixes
- **`shaders/basic.slang:213-227` (non-PBR fallback):**
  - `lightDir = -sceneData.sunlightDirection.xyz` is **not normalized**, and `multiplier` is **not clamped** with `saturate()`, so back-facing surfaces subtract light / produce negative radiance.
  - `normalize(input.outNormal)` is computed twice (`lines 215, 217`), and `someColor` is a placeholder variable name.
  - `sceneData.ambientColor` (`gpu_shared.h:169`) is never read in `basic.slang` (`shadePBR` hardcodes hemisphere colors at line 189).
  - Extract `sampleShadowPCF(...)` from `sunShadow` (`lines 81-114`) so cascade selection, normal bias, and the 4×4 PCF kernel are separate readable steps.
- **`shaders/editor_grid.slang:36-116`:**
  - Replace the float-encoded `viewportMode.z` (`< 0.5` / `> 0.5`) with an explicit `uint mode` (`GUIDE_MODE_GRID` / `GUIDE_MODE_AXES` in `gpu_shared.h`), name the magic constants (`kGridFadeStart = 25.0`, `kGridFadeEnd = 100.0`, `kAxisVertexCount = 18`), and split `vertexMain`/`fragmentMain` into `gridVertex`/`axisVertex` and `gridFragment`/`axisFragment` helpers.
- **`shaders/frustum_cull_comp.slang:21,68,89`:** Update stale comment referencing `writeCullDescriptor in vk_engine.cpp` (now `GpuCuller::writeDescriptor`), and avoid reading `opaqueWork[t]` twice.

---

## Part 6: Lifecycles, Ownership, Concurrency & Error Handling

### 6.1 Standardize Lifecycle & Teardown Conventions
- **Principle:** *Principle of Least Surprise.* Similar objects should have identical interfaces.
- **Where:** `src/vk_engine.cpp:155-198`. Look at the 6 different teardown verbs currently called side-by-side in `VulkanEngine::cleanup()`:
  ```cpp
  assetStreamer.shutdown();
  meshPipelines.clearResources(device);
  editorGuides.cleanup(device);
  shadowPass.destroy(device);
  bloomPass.destroy(device);
  gpuScene.release();
  gpuCuller.destroy(device);
  gpuProfiler.destroy(device);
  ```
- **Also:** `GpuCuller::destroy(VkDevice device)` (`gpu_culler.h:61`) takes `device` even though `GpuCuller` already stores `device_` (`gpu_culler.h:85`) and ignores `device_` during destroy! And member naming mixes `trailingUnderscore_` (`GpuScene`, `GpuCuller`, `ShadowPass`, `BloomPass`) with no underscore (`EditorGuides`, `GpuProfiler`, `VulkanEngine`).
- **How to refactor:** Pick one convention across the entire repo—e.g.:
  - `init(...)` / `destroy(...)` for every Vulkan subsystem.
  - `trailingUnderscore_` for private class members (matching your newest classes).
  - Default-initialize **all** class members (`= VK_NULL_HANDLE`, `= nullptr`, `{}`) so partial initialization failure never leaves garbage handles.

### 6.2 Harden RAII Resource Handles & Concurrency Seams
- **Global `DeletionQueue` pointer (`shared/vk_deletion_queue.cpp:6`, `shared/vk_types.h:24-100`):**
  - `AllocatedImage` and `AllocatedBuffer` destructors call `vkutil::deferDestroy*`, which dereferences a file-scope `activeQueue` pointer guarded only by `assert(activeQueue)` (compiled out in Release!).
  - Move constructors/assignments (`vk_types.h:41-61, 81-99`) leave `imageExtent`/`imageFormat`/`size`/`info` stale on moved-from objects, and both types lack `reset()` and `explicit operator bool() const`.
  - `DeletionQueue::Entry` (`vk_deletion_queue.h:27-34`) packs all 4 Vulkan handle types into every entry; a `std::variant<ImageEntry, BufferEntry, SamplerEntry, ImageViewEntry>` makes ownership explicit and lets `BloomPass::destroyTargets()` (`bloom_pass.cpp:63`) stop passing `VK_NULL_HANDLE` image/allocation to `deferDestroyImage`.
- **`AssetStreamer` concurrency & staging-budget safety (`src/asset_streamer.h`, `src/asset_streamer.cpp`):**
  - **Narrow worker access:** Workers currently receive `VulkanEngine*` (`asset_streamer.h:108`) just to read `device` and `allocator`. Pass a dedicated `struct GpuUploadResources { VkDevice device; VmaAllocator allocator; };` so worker threads physically cannot touch main-thread-only `VulkanEngine` fields.
  - **Explicit timeline parameter:** `recordUploads(VkCommandBuffer cmd)` secretly reads `engine->timelineValue + 1` (`asset_streamer.cpp:468`). Pass `uint64_t signalTimelineValue` explicitly.
  - **RAII `StagingLease`:** `liveStaging` is manually incremented/decremented across 5 places, and early-return paths (`onImported:296`, `recordUploads:516`) plus `shutdown()` (`lines 64-85`, which never resets `liveStaging = 0` or `stopping = false`) can leak the budget. A tiny move-only `StagingLease` that calls `releaseStaging(bytes)` in its destructor makes budget leaks impossible.
  - **Guard `requestLoad`:** Check `if (!executor || stopping) return false;` before calling `executor->silent_async(...)` (`asset_streamer.cpp:102`).
  - **Simplify `LoadJob::textureSlots`:** Currently `std::vector<std::vector<std::pair<int, VkSampler>>>` (`asset_streamer.h:62`), yet only ever holds 1 entry per texture with `defaultSamplerLinear`. Simplify to `std::vector<int>` (or `struct TextureSlot`).
- **`UploadBatch` hazards (`src/upload_batch.h/.cpp`):**
  - `submitAndWait()` lacks `if (submitted) return;` (double-submit hazard).
  - `~UploadBatch()` silently calls `submitAndWait()`—which stalls the GPU and can `abort()` if an exception unwinds mid-batch! Prefer explicit `submitAndWait()` with `assert(submitted)` in `~UploadBatch()`.
  - Make `uploadMesh` take `std::span<const uint32_t>` / `std::span<const Vertex>` and `uploadImage` take `const void*`.
- **`Application` RAII (`src/app/application.h/.cpp`, `src/main.cpp`):**
  - Move `app.cleanup()` into `~Application()` (with an RAII guard for `NFD_Init`/`NFD_Quit`, checking `NFD_Init()`'s return value) so an exception in `app.run()` still cleans up cleanly.
  - Make `Application`'s members `private`, delete unused `Application::resizeRequested` (`application.h:17`), and remove unused `#include <vk_engine.h>` from `main.cpp:1`.

### 6.3 Unify Error Handling & Logging
- **Principle:** *Pick one failure strategy per layer and stick to it.*
- **What's happening today:**
  - **Errors:** `VK_CHECK` calls `abort()` (and prints to `stdout` without a newline, file, or line number: `shared/vk_types.h:140-147`); `EditorGuides::init` and `runtimePath` throw `std::runtime_error`; `ShadowPass::init` and `createComputePipeline` print + `abort()`; `PipelineBuilder::buildPipeline` logs and returns `VK_NULL_HANDLE`; `DescriptorAllocator::initPool` (`vk_descriptors.cpp:54`) ignores `VkResult` completely; `Model` uses a zombie-object `bool loaded` flag (`model.h:53`); `loadGltf` returns a double-nullable `std::optional<std::shared_ptr<LoadedScene>>`.
  - **Logging:** 4 different sinks (`std::cerr`, `std::cout`, `fmt::print` without newline, `fmt::println`).
- **How to refactor:**
  1. Upgrade `VK_CHECK(expr)` to print `stderr` with `#expr`, `__FILE__`, `__LINE__`, and a newline (and move it to `shared/vk_check.h` so `vk_types.h` doesn't drag `<fmt/core.h>` and `<vulkan/vk_enum_string_helper.h>` into every file).
  2. Standardize all logging on `fmt::println(stderr, ...)` for errors/warnings and `fmt::println(...)` for info.
  3. Wrap `VkShaderModule` in a 10-line RAII helper (`ScopedShaderModule`) so `ShadowPass::init` (`shadow_pass.cpp:25-31`) and `MeshPipelines::buildPipelines` never leak modules on partial failure.

---

## Part 7: Tactical Readability, Decomposition, Header Hygiene & Bugs

### 7.1 Long Functions to Decompose
A good rule of thumb: when a function exceeds ~50–60 lines or mixes multiple abstraction levels (e.g., UI layout + picking math + projection matrix conversion), extract named helpers whose names read like an outline.

| Function | Location | Lines | Suggested Split |
|---|---|---|---|
| `Editor::handleUi` | `src/app/ui.cpp:573-701` | 128 | Split `ui.cpp` (773 lines) into `editor_ui.cpp` (dockspace, menu bar, viewport interaction) + `editor_panels.cpp` (Scene, Inspector, Stats, Post-process, Lights). Delete dead `Editor::setupTheme()` (`ui.cpp:708-773`) or wire it up. |
| `importModel` | `src/vk_loader.cpp:585-724` | 140 | Extract `mergeGeometry()`, `convertMaterials()`, `convertInstances()`. Move `generateEmissiveLights()` (`lines 492-581`) to `src/model/emissive_lights.*`. |
| `AssetStreamer::onImported` | `src/asset_streamer.cpp:293-423` | 130 | Extract `buildMaterials()`, `buildMeshes()`, `buildNodes()`. |
| `AssetStreamer::recordUploads` | `src/asset_streamer.cpp:464-545` | 82 | Extract `recordGeometryUploads()` and `recordTextureUploads()`. |
| `AssetStreamer::decodeTexture` | `src/asset_streamer.cpp:208-287` | 80 | Extract `decodeDdsTexture()` and `decodeRasterTexture()`. Extract shared `openAndParseDds()` in `src/model/dds.*` (duplicated in `dds.cpp:128-136`). |
| `drawOrientationWidget` | `src/app/orientation_widget.cpp:36-153` | 118 | Extract `validateInputs()` and `applyCameraOrientation()`. Drop unused `<algorithm>`, `<array>`, `<cfloat>`. |
| `TransformGizmo::draw` | `src/app/transform_gizmo.cpp:42-143` | 102 | Group the 9 parameters into `ViewportRect` / `GizmoView` structs, add a tiny RAII scope guard for `ImGuizmo::PushID/PopID + Enable(true)` to remove 3× repeated cleanup, and replace raw `Node* selectedNode_` with `std::weak_ptr<Node>` to prevent ABA pointer reuse. |

### 7.2 Duplicated Helpers Worth Extracting
- **Image upload + mip generation:** Duplicated between `UploadBatch::uploadImage` (`upload_batch.cpp:106-128`) and `AssetStreamer::recordUploads` (`asset_streamer.cpp:520-529`). Extract `vkutil::recordImageUpload(...)` in `shared/vk_images.h`.
- **AABB → `Bounds`:** Duplicated in `vk_loader.cpp:413-415` and `vk_loader.cpp:620-622`. Add `Bounds::fromMinMax(min, max)`.
- **Viewport + scissor setup:** Repeated in `vk_engine.cpp:640-643`, `shadow_pass.cpp:133-137`, `editor_guides.cpp:64-67`. Extract `vkutil::setViewportAndScissor(cmd, extent)`.
- **Unnecessary `const_cast` & duplicate path parsing in `ui.cpp`:**
  - `ui.cpp:514`: `const_cast<ImGuiViewport*>(&viewport)` — take `ImGuiViewport*` or use `ImGui::GetBackgroundDrawList()`.
  - `ui.cpp:451`: Re-parses `std::filesystem::path(file.path).filename().string()` even though `file.name` already stores it (`ui.cpp:100`).

### 7.3 Header Hygiene & Include Traps
- **`shared/camera.h:1-2`:** **Missing `#pragma once`!** Also includes heavy `<vk_types.h>` (Vulkan, VMA, `fmt`, `gpu_shared.h`) just for `glm::vec3`/`glm::mat4`, and leaves `velocity` and `position` uninitialized.
- **`shared/vk_images.cpp:5-6`:** Defines `#define STB_IMAGE_IMPLEMENTATION` even though `vk_images.cpp` never calls `stbi_*`! Move it to a dedicated `stb_image_impl.cpp` (or the actual consumer) so refactoring `vk_images.cpp` never causes mystery linker errors.
- **`shared/vk_initializers.h:5`:** Includes `<vk_types.h>` when it only needs `<vulkan/vulkan.h>` and `<cstdint>`.
- **Missing direct includes (relying on transitive includes):** `vk_pipelines.h` (`<vector>`), `vk_resources.cpp` (`<cmath>`, `<algorithm>`), `vk_images.cpp` (`<cmath>`). Unused include: `<deque>` in `vk_descriptors.h:5`.
- **Namespace & style consistency:**
  - `shared/` mixes global namespace, `vkutil::`, `vkinit::`, and `learning::` (`rendering_math.h` — rename to `math::` or `vkutil::`).
  - `vk_engine.cpp` mixes tabs and spaces, `snake_case` (`debug_messenger`, `window_flags`, `pool_sizes`) and `camelCase`, and Hungarian `bUseValidationLayers`. Adding a `.clang-format` file at the repo root will permanently eliminate formatting drift.

### 7.4 Concrete Edge-Case Bugs & Dead Code Found During Review
- **Bindless texture slot leak (`src/vk_engine.cpp:1457-1486, 1508-1520`):** `globalTextureCount` only increments and `forgetGlobalTexture` never reclaims slots. Repeatedly loading/reloading models will eventually hit `MAX_GLOBAL_TEXTURES (4096)` and `abort()`. A deferred free-list tied to the frame timeline fixes this cleanly.
- **Non-triangle mesh OOB write (`src/model/model.cpp:95, 132`):** `newMesh.indices.resize(mesh->mNumFaces * 3)` + `newMesh.indices[f * 3 + j]` assumes every face has 3 indices. `aiProcess_SortByPType` separates lines/points into separate meshes rather than removing them. Skip non-triangle meshes or only push faces with `mNumIndices == 3`.
- **DDS integer overflow & unchecked `tellg()` (`src/model/dds.cpp:103-104, 130`, `src/asset_streamer.cpp:215`):** Check `tellg() < 0` before casting to `size_t`, use `(size_t(w) + 3) / 4`, and check `levelSize > size - offset`.
- **`Camera` WASD key-chord & unclamped pitch (`shared/camera.cpp:35-44`):** Releasing `W` while `S` is held zeroes `velocity.z` (track 4 key-down bools instead), and `pitch` isn't clamped to `±89°`.
- **Depth-aspect check (`shared/vk_resources.cpp:52-55`):** Only checks `format == VK_FORMAT_D32_SFLOAT` for `VK_IMAGE_ASPECT_DEPTH_BIT`.
- **`ImGui_ImplVulkan_InitInfo` (`src/vk_engine.cpp:1212, 1241-1242`):** Uses XOR `io.ConfigFlags ^= ImGuiConfigFlags_IsSRGB` (fragile if default changes) and hardcodes `MinImageCount = 3; ImageCount = 3;` instead of using the actual swapchain image count.
- **Hardcoded dynamic state count (`shared/vk_pipelines.cpp:86`):** `dynamicStateCount = 7` instead of `static_cast<uint32_t>(std::size(state))`.
- **Division-by-zero guard (`src/app/scene_picking.cpp:15`):** Guard `viewportRay` against `rectSize.x <= 0 || rectSize.y <= 0`.
- **Dead code to delete:** `VulkanEngine::freezeRendering` (`vk_engine.h:269`), `Application::resizeRequested` (`application.h:17`), `Editor::setupTheme` (`ui.h:17`, `ui.cpp:708-773`), `DescriptorAllocator::clearDescriptors` (`vk_descriptors.h:26`), `vkutil::transitionImageForTransferSrc` (`vk_images.h:27`), `loadGltf` (`vk_loader.cpp:31-481`, if Assimp is the sole path), `shaders/hiz_pyramid_comp.slang` (move to `exercises/`).

---

## Part 8: Suggested Learning & Refactoring Roadmap

To get the most learning value without ever breaking the renderer, tackle these in small, build-and-verify steps (one PR/commit per item):

1. **Quick Wins & Hygiene (1–2 hours):**
   - Add `#pragma once` to `shared/camera.h` and remove its `<vk_types.h>` include.
   - Move `STB_IMAGE_IMPLEMENTATION` out of `shared/vk_images.cpp`.
   - Fix the concrete bugs: `basic.slang` non-PBR `normalize`/`saturate`, `model.cpp` non-triangle face guard, `dds.cpp` `tellg()`/overflow checks, `BloomPass` `mipCount_ == 0` guard, `vk_descriptors.cpp` `VK_CHECK`, `camera.cpp` WASD + pitch clamp.
   - Delete dead code (`freezeRendering`, `Application::resizeRequested`, `clearDescriptors`, `transitionImageForTransferSrc`, move `hiz_pyramid_comp.slang` to `exercises/`).
   - Add a `.clang-format` config.

2. **Data Modeling & Single Source of Truth (2–3 hours):**
   - Replace `Node`/`MeshNode` `dynamic_cast` with `std::shared_ptr<MeshAsset> mesh` on `Node`; replace unused `LoadedScene` maps with `std::vector`; remove `GLTFMaterial` wrapper.
   - Convert `TextureRequest` to `std::variant`.
   - Consolidate remaining push constants, bindings, workgroup sizes, and `static_assert`s into `shaders/gpu_shared.h`.
   - Retire `loadGltf()` (or convert it to return `SceneImport`) and collapse `Model` into direct `importAssimpScene() -> SceneImport`.

3. **Pass Symmetry & Explicit State (2–3 hours):**
   - Decouple `ShadowPass` from `CpuDrawList` and compute shadow bounds over `opaqueIds()` only.
   - Make `GpuCuller`'s transparent work per-slot (or returned from `prepare()`) and move profiling outside `GpuCuller::record()`.
   - Unify teardown method names (`init`/`destroy`) and `trailingUnderscore_` across all passes; add `EditorGuideSettings`.
   - Add `StagingLease` RAII and narrow `GpuUploadResources` in `AssetStreamer`.

4. **Break the Circular Dependency & Split `ui.cpp` (2–3 hours):**
   - Convert `ui.cpp` and `orientation_widget.cpp` globals into `EditorUi` and `OrientationWidget` classes owned by `Application`.
   - Pass a UI callback into `VulkanEngine::renderFrame()` so `vk_engine.cpp` no longer includes `app/ui.h`.
   - Split `ui.cpp` into `editor_ui.cpp` and `editor_panels.cpp`.

5. **Decompose `VulkanEngine` (1 subsystem at a time):**
   - Extract `TonemapPass` → `BindlessTextureTable` (with free-list) → `DefaultResources` → `Swapchain` → `VulkanContext`.
   - Make `VulkanEngine` fields `private` and expose a narrow API to `EditorUi`.

By the end of Step 5, `VulkanEngine` will shrink from ~1,520 lines to a crisp ~250–350 line frame orchestrator that reads like a table of contents for your entire renderer.
