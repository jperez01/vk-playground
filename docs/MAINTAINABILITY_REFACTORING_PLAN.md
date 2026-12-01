# Renderer maintainability refactoring plan

The goal is to make `vk-playground` easier to read, extend, and onboard into without changing what it renders. This plan complements the [commercial-engine feature roadmap](COMMERCIAL_ENGINE_ROADMAP.md); new import behavior, lighting features, and performance work belong there. Land these refactors independently so behavior changes and regressions are easy to attribute.

## Design rule: hide boilerplate, not ordering

Keep [`VulkanEngine::draw()`](../src/vk_engine.cpp#L570) as the readable frame outline: acquire → background → geometry → tone map → blit → UI → submit/present. A helper can fill in Vulkan structures or remember the last binding. The pass code should still make it possible to see what resource was written, who uses it next, and which dependency connects them.

[`SurfaceBinder`](../src/surface_binder.h#L8) is a useful model: it suppresses redundant bindings but leaves the actual draw with the caller. [`UploadBatch`](../src/upload_batch.cpp#L134) owns staging through upload completion; that ownership does not replace the barriers that make copies visible to their consumers. Buffer/image wrappers enqueue deferred destruction; the [timeline-driven deletion queue](../shared/vk_deletion_queue.h) and engine shutdown still determine when actual destruction is safe. Presentation retirement is separate from graphics retirement.

## Implementation order

### 1. Make scene membership private

**Problem.** [`loadedScenes`](../src/vk_engine.h#L242) is publicly writable, but [`setScene()`](../src/vk_engine.cpp#L609) is the path that advances the scene structure revision. The revision gates the rebuild of the GPU object table, cull resources, and every frame slot's object descriptor. A direct map write can bypass that contract.

**Change.** Keep the map and its revisions private. Expose a const-reference view for editor enumeration, and keep `setScene()` as the only membership writer. A const view of a map of shared pointers does not make the nodes immutable; node edits are a separate boundary addressed in step 3. The engine owns loaded scenes, editor selection observes them weakly, and `GpuScene` borrows node pointers until rebuild. Leave the idle wait, descriptor rewrites, and publication order together. Do not introduce a registry or stable asset IDs in this PR.

**Acceptance.** Import a model, select and transform a node, then reload the same path. The transformed node renders where expected before replacement; reload replaces rather than duplicates the file, clears the old selection, and rebuilds correctly in both CPU and GPU culling modes. Failed import leaves the loaded scene unchanged.

### 2. Group swapchain state by acquired image

**Problem.** [Six parallel vectors](../src/vk_engine.h#L157) describe the same acquired image. The relationship between these vectors is manual, and a reader has to distinguish their image index from a frame-slot index throughout acquire, draw, present, and teardown.

**Change.** Replace those vectors with one `SwapchainImageState` vector holding the borrowed swapchain image, owned view, render-finished semaphore, present fence, and initialization/present-pending flags. Take a reference to the record after successful acquire and retain the image index for `vkQueuePresentKHR`. Keep the acquire semaphore, command buffer, and last-submit timeline value on `FrameData`. Keep wait/reset/signal/destroy calls explicit, not in this record's constructor or destructor. Preserve the acquire wait scope, graphics signal scope, presentation wait, and frame advancement after submission, including an out-of-date present. Do not put WSI retirement on the graphics deletion queue or change resize policy in the same PR.

| Scope | Completion proof |
|---|---|
| Frame slot: CPU re-records commands and reuses slot-owned resources | The slot's last graphics timeline value has completed. |
| Acquired image: reuse its presentation resources or destroy the old swapchain generation | Its previous present has retired, as tracked by the per-image present fence in [`beginFrame()`](../src/vk_engine.cpp#L257) and [swapchain teardown](../src/vk_engine.cpp#L1025); graphics completion alone is not enough. |

**Acceptance.** In Debug, inspect startup, resize, minimize/restore, present-mode switching, and normal shutdown. Check the restored image and UI and retain all validation output through exit. Do not count a resize as proof that an out-of-date return was exercised unless that return was observed.

### 3. Put editor changes behind narrow operations

**Problem.** The [present-mode widget](../src/app/ui.cpp#L288) assigns `presentMode` and separately sets `resizeRequested`. The [gizmo](../src/app/transform_gizmo.cpp#L124) writes the local matrix and refreshes descendants; its [caller](../src/app/ui.cpp#L410) separately marks GPU transforms dirty. Both are invariants that callers have to remember.

**Change.** Start by replacing the widget's two writes with `requestPresentMode(mode)`; let the renderer decide when recreation is requested. Then have the gizmo propose a local matrix and let one scene operation commit it, refresh descendants, and mark GPU transforms dirty. Preserve full affine transforms and singular-parent rejection. Give panels read-only stats and narrowly scoped settings rather than broad mutation access. If file-static editor state becomes a barrier, move panes, selection, and the gizmo to one editor-owned instance; do not make a class per pane. Rename the one-frame engine `run()` to `renderFrame()` independently from changes to timing or input.

**Acceptance.** Present-mode requests still recreate the swapchain as before. Gizmo drags under a rotated/scaled parent preserve descendant transforms in None, CPU, and GPU modes. Keep projection available before UI widgets, the camera view updated after widget input, and key releases delivered even when UI captures input.

### 4. Separate CPU draw-list preparation from recording

**Problem.** [`drawGeometry()`](../src/vk_engine.cpp#L699) combines visibility filtering, sorting, statistics, binding, and command emission. Its scratch buffers live on the engine despite being private to this path.

**Change.** Put visibility filtering, sorting, and reusable scratch in a `CpuDrawList` value. Let preparation accept the object view and camera/frustum inputs, then expose ordered opaque and transparent IDs and any counts the caller needs. Leave draw commands, `firstInstance = objectId`, and rendering scope in the recorder. Preserve culling and sort behavior and the timing boundaries. Keep the shared opaque → guides → transparent order, including the rebind after guides. Do not force CPU and GPU culling into a common interface: one produces CPU lists; the other writes per-slot indirect commands.

**Acceptance.** Compare fixed-camera images and visible counts in None and CPU modes with opaque and overlapping transparent surfaces; move a surface out of the frustum, then switch to GPU and back. GPU readback counters describe an earlier frame, not the current one. Treat sort elimination as separate performance work.

### 5. Give GPU-facing layouts one source of truth

**Problem.** `Vertex` is declared in both [C++](../shared/vk_types.h#L138) and [Slang](../shaders/basic.slang#L3). The same duplication exists for materials and scene uniforms. Small changes can make otherwise valid C++ and Slang disagree about device memory.

**Change.** Start with `Vertex` only. Follow the pattern in [`gpu_shared.h`](../shaders/gpu_shared.h) and assert offsets and stride against the current ABI for position, normal, UV halves, and color. Compile both host code and shaders; don't change how data is interpreted to make the refactor fit. Move material and scene records separately, preserving padding/stride, matrix layout, and existing C++ defaults. Keep GPU layout changes separate from PBR, lighting, and importer behavior changes.

**Acceptance.** ABI assertions pass; mesh shaders compile; a textured mesh renders with the same placement, UVs, and normals in both draw paths. Keep field layout and shader behavior unchanged.

### 6. Make shader entry points and onboarding explicit

**Problem.** [CMake](../CMakeLists.txt#L31) discovers Slang files and searches source text for entry-point names. A newcomer has to infer which files actually compile, which are includes, and which outputs must ship. The README also describes glTF loader routing and a culling default that differ from current source.

**Change.** Give shaders one explicit CMake list of source, stage, entry point, and output. Derive compilation, staging, and startup resource checks from those outputs; retain include dependencies and SPIR-V names. Keep the `demo → RuntimeResources → Shaders` dependency. In the README, document the actual File → Load route and default culling mode as of the change, and put the two reading paths below next to the frame diagram.

**Acceptance.** The shader target emits the same resources, include edits trigger recompilation, the built executable starts from its staged resources without a model, and newcomer instructions match actual behavior.

## Two code-reading paths

1. **One frame:** [`Application::run()`](../src/app/application.cpp#L27) owns the SDL loop → [`VulkanEngine::run()`](../src/vk_engine.cpp#L762) advances one frame → [`draw()`](../src/vk_engine.cpp#L570) shows the pass order → [`basic.slang`](../shaders/basic.slang#L22) uses the draw's `firstInstance` to look up the GPU object.
2. **One import:** [File → Load](../src/app/ui.cpp#L328) calls the [Assimp-backed loader](../src/vk_loader.cpp#L481) today → [`setScene()`](../src/vk_engine.cpp#L609) publishes only a successful import → [GPU scene rebuild](../src/vk_engine.cpp#L587) rebuilds object data and cull resources and updates descriptors → [`GpuCuller`](../src/gpu_culler.cpp#L150) records indirect draws in GPU mode. Follow a gizmo edit separately to see the cheaper transform-only update path.

## Scope and verification

- **First two PRs:** scene membership first, swapchain per-image state second. Do not combine either with feature work or synchronization changes.
- Leave the explicit frame sequence, graphics/presentation completion proofs, and upload/rebuild waits in place. Consider extracting a swapchain owner only after its state and lifecycle are cohesive. Do not start with a render graph, a generic resource manager, or a renderer-wide breakup.
- For renderer/lifecycle changes, use the [Debug renderer check](../.omp/skills/renderer-check/SKILL.md) and exercise the relevant acceptance scenarios. Report build, visual/runtime, and validation separately. None of these checks are represented as already run by this plan.
