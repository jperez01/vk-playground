# Frustum culling: completion roadmap and session handoff

Prepared: 2026-11-23  
Updated: 2026-11-27  
Branch: `feature/aabb-frustum-culling`

This repository document is the canonical roadmap after merge. A matching snapshot is saved in the personal vault's `AI Docs/OMP` folder for convenient reading; update the repository version as implementation progresses.

## 1. What “complete” means

There are two distinct goals:

1. **CPU frustum culling:** conservatively reject draw surfaces outside the camera's viewing volume. The implementation is present; remaining work is closing the correctness and validation checklist below.
2. **GPU-driven frustum culling:** let compute determine visibility and produce commands consumed by drawing. This is a subsequent learning/performance project, not a requirement for calling the CPU implementation complete.

CPU-generated indirect drawing is the bridge between them. Batching and command compaction are later optimizations. Occlusion culling, frame graphs, mesh shaders, and temporal reconstruction are separate projects—not hidden completion requirements.

The correctness invariant throughout:

> Reject only when a surface's conservative bounds prove it is outside. Keeping an invisible surface costs work; rejecting visible geometry is a rendering bug.

Passing the frustum test means **potentially visible**. An object behind a wall can still pass; depth testing and occlusion culling address different questions.

## 2. Current implementation and ownership

### Reusable math

`shared/rendering_math.h` and `shared/rendering_math.cpp`, built by the `rendering_math` CMake library:

- `learning::computeWorldBounds(localCenter, localHalfExtents, worldTransform)` builds a world-axis-aligned enclosure from eight transformed corners. Storage is a fixed array, not a per-object heap allocation.
- `learning::extractFrustumPlanes(viewProjection)` extracts inward-facing, unnormalized world-space planes from `projection * view`.
- `learning::isBoxPotentiallyVisible(center, halfExtents, planes)` rejects a box when any plane excludes its entire extent.

The namespace remains `learning` so existing callers stay consistent. No duplicate implementation is kept in the renderer or exercise runner.

The library exports its include directory, C++20 requirement, GLM dependency, and `GLM_FORCE_DEPTH_ZERO_TO_ONE`. Consumers include `rendering_math.h` and link `rendering_math`; they never include a `.cpp` file or manually duplicate include paths.

### Renderer integration

`VulkanEngine::drawGeometry` in `src/vk_engine.cpp`:

1. Extracts camera planes once when frustum culling is enabled.
2. Converts each candidate surface's local bounds into a world-space box.
3. Filters opaque and transparent candidates using the shared box test.
4. Retains opaque state sorting and transparent back-to-front sorting.
5. Records the existing direct indexed draws.

Loader `Bounds::extents` are already half-extents. `RenderObject::transform` includes the node's world transform. Parent changes therefore affect the bounds computed by this path without adding a separate cache.

The previous engine-local sphere culling and plane extraction helpers have been removed. This is a clean cutover, not a second independent implementation to maintain.

### GPU culling path (`View -> Culling -> GPU frustum`)

`VulkanEngine::cullMode` (`CullMode::None`, `Cpu`, `Gpu`; View → Culling) selects `drawGeometryGpuCulled` for `Gpu` and `drawGeometry` otherwise, at one call site in `recordGeometryPass`. The CPU path contains no GPU branches.

1. `rebuildGpuScene` runs only when the scene structure changes (`sceneStructureVersion`: a model is loaded or replaced). It waits for the device to go idle, then calls `GpuScene::rebuild`, which walks every loaded scene once and builds a persistent table of `GpuSceneObject`s, one per (MeshNode, surface), whose index is the object ID. It writes the device-local `objectBuffer` (`GPUObjectData`), `cullDataBuffer` (`GPUCullData`) and `opaqueWorkBuffer` (`GPUCullWorkItem`) in (pipeline, index buffer) order, and caches the opaque runs. The per-frame-slot `compactedBuffer`, `runCountBuffer`, `transparentWorkBuffer` and `transparentCommandBuffer` are owned by `GpuCuller`; `GpuCuller::resize()` rebinds them after each rebuild.
2. Each frame the CPU sorts only the transparent object IDs far to near, writes them (4 bytes each) into the slot's host-mapped `transparentWorkBuffer`, and builds the transparent runs. It writes nothing per opaque object.
3. Transform edits: the UI calls `VulkanEngine::markTransformsDirty(node)` when the gizmo reports an edit, which forwards to `GpuScene::markTransformsDirty`. That marks the node and its subtree. At the start of the next geometry pass, `GpuScene::flushDirty` writes only those objects into a per-frame staging buffer and copies them into `objectBuffer`, with a barrier before the copy (earlier shader reads → copy) and one after it (copy → vertex, fragment and compute reads).
4. `GpuCuller::record()`, called from `VulkanEngine::recordGpuCulling`, clears the device-local stats and run counters with `vkCmdFillBuffer` (clear → compute barrier), pushes `opaqueCount` and `transparentCount`, and dispatches `shaders/frustum_cull_comp.slang` (workgroup size `CULL_WORKGROUP_SIZE`, 64). Threads `[0, opaqueCount)` take opaque work items and the next `transparentCount` take transparent entries. The shader computes world bounds from `objects[id]` and `cullData[id]` with the same eight-corner min/max math as `learning::computeWorldBounds`, and tests them against the frustum planes from SceneData. A visible opaque surface writes its complete draw command to `compactedBuffer` at `runStart + atomicAdd(runCounts[run])`. A transparent surface writes its command in place on every dispatch, with `instanceCount` 0 or 1. Every visible surface also bumps the visible draw/triangle counters. One barrier makes the shader writes visible to the draw-indirect reads and to a `vkCmdCopyBuffer` of the stats into the host-readable `cullStatsReadback`; a final barrier makes that copy visible to host reads. The dispatch runs before `vkCmdBeginRendering`, because a dispatch cannot be recorded inside a rendering instance.
5. `drawGeometryGpuCulled` draws each opaque run with one `vkCmdDrawIndexedIndirectCount` (records from `compactedBuffer`, count from `runCountBuffer`, max count = run length) and each transparent run with one `vkCmdDrawIndexedIndirect` over its fixed commands. Each draw's `firstInstance` is the surface's stable object ID, which the vertex shader uses to read `objects[SV_StartInstanceLocation]`. The draws do not re-sort. See Milestone D for the object-data buffer and `firstInstance` object IDs it relies on.
6. `GpuCuller::collect()` publishes a frame slot's counters the next time that slot is used, after `beginFrame`'s timeline wait, so the read does not stall. The Stats window therefore shows the shader's visible draw and triangle counts two frames late. The CPU never learns per-surface decisions.

In this mode the CPU visibility test is skipped. `GPUCullData`, `GPUCullWorkItem` and `GPUCullPushConstants` are defined once in `shaders/gpu_shared.h`, included by C++ and Slang. `GPUObjectData` is defined there too, shared by C++, `basic.slang` and the cull shader; its 144-byte size is asserted in `shared/vk_types.h`. `GPUCullStats` stays in `shared/vk_types.h` with a size assertion, and its layout is mirrored by the `cullStats` buffer in `frustum_cull_comp.slang`, which must change with it. Hidden transparent surfaces keep a zero-instance command; hidden opaque surfaces are dropped by compaction.

### Controls and diagnostics

- **View -> Culling:** CPU frustum is the default; None bypasses bounds/visibility work and submits all candidate surfaces.
- **Stats -> culled surfaces:** rejected surfaces / candidate surfaces, not scene-node counts.
- Existing draw and triangle counters show the resulting submission workload.
- `EngineStats::candidateSurfaces` and `culledSurfaces` hold the counts; `VulkanEngine::cullMode` (`None` or `Cpu`) controls the path.
- **View -> Culling -> GPU frustum:** with it selected, Stats draw calls, triangles, and culled/candidate surfaces come from the shader's counters, two frames late. For about two frames after switching to it, Stats still show earlier CPU values. Draw calls then means visible draws, not API calls.

The renderer still draws across the full window underneath opaque editor panes. Do not assume the central dock opening defines the projection/frustum independently.

### Tests

`exercises/rendering_exercises.cpp` is one combined runner, linked against the same production math library as `demo`. It currently contains **111 checks**:

- 99 box/plane and extraction checks, including canonical Vulkan depth, a clip-space reference comparison, camera translation/rotation, finite reversed-Z, and the Vulkan Y flip.
- 12 world-bounds checks covering translations, nonuniform/negative scaling, rotations, parent-child transforms, shear, collapsed axes, and zero-size boxes.

Run from an MSVC developer environment:

```powershell
cmake --build cmake-build-debug-visual-studio --target rendering_exercises
ctest --test-dir cmake-build-debug-visual-studio -R "^rendering_exercises$" --output-on-failure
```

The runner is excluded from normal builds and its executable stays inside the selected build tree. There is no test `main()` or test-build macro in the reusable math library.

### Window lifecycle fix included in this branch

A Debug lifecycle smoke run reported `VUID-VkSwapchainCreateInfoKHR-imageExtent-01689`: swapchain creation received a zero extent during window minimization/resizing.

The fix:

- Checks minimized state and drawable size.
- Checks Vulkan surface capabilities before retiring existing swapchain resources.
- Makes recreation report success/deferral; `run()` skips the frame while recreation remains pending.
- Adds a small local vk-bootstrap guard at its final extent selection, returning out-of-date before issuing an invalid zero-extent creation.
- Creates render targets using the actual swapchain extent.

A late surface change can still cause creation to defer after old resources were retired. That state deliberately keeps a null swapchain and a pending resize; no acquisition/rendering may occur until recreation succeeds. Existing graphics-completion and presentation-fence retirement remain in place.

## 3. Verification already obtained—and its limits

- Debug builds passed for the culling integration and subsequent window fix.
- The shared-math exercise runner passed all 111 checks.
- Live culling controls and counters were exercised with the real local `structure_mat.glb` asset. Observed counts included 48 submitted draws from 457 candidates with culling enabled and 457 with it disabled.
- The camera changed between those captures. **Do not claim a same-pose pixel-equivalence test or a speedup from those numbers.**
- The user reported that culling worked and later reported that the minimize/restore fix seemed to work.
- A targeted renderer session closed normally with no captured validation error lines. The earlier lifecycle smoke still recorded the zero-extent error before the window fix.
- **Post-window-fix validation output has not been independently reviewed.** User-reported recovery is runtime feedback, not proof that the validation log is clean.
- No optimized performance benchmark has been recorded.
- GPU culling: Debug build passed. The user reported the GPU path working in the app after the stats readback was added. No same-pose CPU/GPU count comparison is recorded here, Debug validation output for this path has not been reviewed, and no timings exist.

The old lifecycle error is not an allowed baseline. If it reappears, investigate it rather than suppressing it or describing that run as validation-clean.

## 4. Milestone A: CPU correctness baseline (closed by user decision, 2026-11-29)

The user closed this milestone without completing the checklist below. The items were not exercised or recorded as passed; treat them as untested, not verified. GPU-path validation (Milestone C) still covers the Debug validation log and CPU/GPU comparison.

### Work (not completed; waived)

- [ ] Review post-fix Debug stdout/stderr through normal shutdown.
- [ ] With a stationary camera, compare culling enabled and disabled on a real scene: visible geometry should not disappear.
- [ ] Move objects/camera across side and depth boundaries; keep intersecting and touching bounds conservatively.
- [ ] Check objects wholly behind the camera and beyond the finite depth range.
- [ ] Exercise both opaque and transparent content. Preserve transparent ordering.
- [ ] Exercise translation, rotation, nonuniform/negative scale, parent transforms, and model replacement in the integrated renderer.
- [ ] Minimize, restore, resize, and close normally; verify rendering resumes and no validation errors are reported.
- [ ] Record the result and any untested scenarios here.

### Acceptance

The user confirms normal rendering/recovery, Debug validation output is checked, CPU tests pass, and no known visible-object rejection remains. Candidate/draw counts behave sensibly when culling is toggled. It is acceptable for conservative bounds to keep extra objects.

Finite nondegenerate camera projections are the current math contract. Infinite-far projections and vertex-deformed/skinned meshes require separate handling; do not claim those are supported by rigid-mesh bounds tests.

Floating-point boundary behavior must be considered explicitly. If a tolerance becomes necessary, derive its scaling for unnormalized planes; do not add an arbitrary epsilon to hide an incorrect matrix or coordinate space.

**The CPU frustum-culling feature is considered complete by decision, not by the checklist above.**

## 5. Milestone B: CPU-generated indirect draws

**Status: implemented and user-tested as a stepping stone, then removed as a separate mode.** Milestone C superseded it: the CPU-written-record path and its `useIndirectDraws` toggle were deleted, and the per-slot indirect buffer and flush/lifetime pattern now serve GPU culling. The direct CPU path with CPU frustum culling remains the comparison reference.

### Work

- [x] Trace the direct `vkCmdDrawIndexed` arguments into a `VkDrawIndexedIndirectCommand` record (`indexCount`, `instanceCount = 1`, `firstIndex`, `vertexOffset = 0`, `firstInstance = 0`).
- [x] Allocate writable indirect-command storage per frame slot with `VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT` and a doubling growth policy (floor 256 records).
- [x] Wait for the slot's previous GPU use before rewriting its records, using the existing timeline wait in `beginFrame`.
- [x] Write records in draw order, not in visibility-loop order.
- [x] Flush host-written ranges.
- [x] Replace each direct call with a one-record `vkCmdDrawIndexedIndirect` call.
- [x] Keep a direct/indirect comparison mode during development (later removed, see status).
- [ ] Verification recorded: the user tested the zero-visible case and direct/indirect comparison. Growth beyond 256 records, model replacement, and resize were not separately recorded, and the Debug validation log was not reviewed.

### Constraints that still apply

An indirect record does not bind a pipeline, index buffer, descriptor set, or per-object push constants. One call per surface is the smallest correctness step; it is **not** a submission optimization claim.

## 6. Milestone C: GPU frustum testing with fixed command slots

Move only visibility decisions onto the GPU. Avoid compaction and GPU-generated draw counts initially.

### Work

- [x] Give each candidate draw surface a stable indirect-command slot (slot = position in final draw order).
- [x] Keep static geometry fields correct and have compute write `instanceCount = 0` or `1` for every candidate each dispatch.
- [x] Upload world-space bounds (storage buffer) and camera planes (push constants) for the frame.
- [x] Use an explicit GPU data layout with matching padded fields and `static_assert`s on size and offsets.
- [x] Include `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` on buffers written or read as storage.
- [x] Start on the existing graphics/compute-capable queue, not async compute.
- [x] Add the same-queue dependency from compute shader write to draw-indirect command read.
- [x] Vertex-shader storage-read dependency: not applicable, because compute writes only `instanceCount`, which vertex shaders do not read.
- [x] Retain per-slot lifetime protection (per-slot buffers, `beginFrame` timeline wait).
- [x] Verify dispatch sizing and shader bounds checks for counts not divisible by the workgroup size: `ceil(n / 64)` groups and `slot >= objectCount` guard; exercised with 457 candidates (457 mod 64 = 9) in the 2026-11-29 session.
- [x] Compare GPU visibility decisions with the CPU reference: at one fixed pose on `structure_mat.glb`, CPU and GPU both reported 48 culled of 457 candidates (user-reported, 2026-11-29). Aggregate counts only; no per-surface comparison, and only one pose recorded.

### Critical edge cases

Zero/all-visible/all-hidden candidates; objects entering and leaving the frustum; moving parents; rotations/nonuniform scale; camera cuts; multiple surfaces per mesh; reload/replacement; count/capacity changes; frame-slot reuse; and normal cleanup.

A visible-only writer leaves stale commands for objects that later become hidden. Every fixed slot needs a current-frame decision.

Keep transforms used for rendering and bounds used for compute consistent. A CPU scene object updated this frame can leave another frame slot stale: track updates per slot or use versions. The latest value is sufficient for ordinary rendering; temporal effects may need additional history.

The original per-draw push constants and bindings can remain while the CPU still issues one call for each candidate. A compact visible-ID list is **not required** for this first GPU-culling version.

### Acceptance

The GPU decisions agree with the CPU reference under the documented numerical/conservative policy. No visible geometry disappears, no stale slot remains visible, lifetime/barrier checks pass, and Debug validation is clean for exercised scenarios.

**At this milestone basic GPU frustum culling is functionally complete.** It need not yet reduce CPU draw-call overhead.

## 7. Milestone D: batch and compact only when measurements justify it

This stage turns a working GPU-culling path into a potential submission optimization.

### Work

- [x] Group draws by compatible state: both paths sort opaque surfaces by (pipeline, index buffer), and `SurfaceBinder` rebinds only when the pipeline or index buffer changes. The GPU path merges consecutive objects in the table with the same pair into one multi-draw. Materials no longer affect draw state; they are read through the object buffer and the bindless texture array. The CPU reference path still issues one draw per surface. Transparent surfaces use the same run merging; draws inside one multi-draw execute in order, so back-to-front order is preserved.
- [x] Replace per-draw push constants with an object-data lookup: `GPUObjectData` (world matrix, normal matrix, vertex buffer address, material address; 144 bytes) in a persistent device-local storage buffer at binding 2 of `globalDescriptor`, built with the object table and updated per dirty object. The mesh pipeline layout has no push constants. Both the CPU and GPU paths use it.
- [x] Object-ID strategy: `firstInstance` carries the surface's stable object ID (its index in the persistent object table), not a per-frame draw-order slot. The vertex shader reads `objects[SV_StartInstanceLocation]`, reads the material once per vertex, and forwards its texture IDs to the fragment shader as flat varyings. The same ID indexes `cullDataBuffer` and `objectBuffer`.
- [x] Device features: `drawIndirectFirstInstance`, `multiDrawIndirect` and `drawIndirectCount` are required at device selection (no fallback path).
- [ ] Measure fixed-slot multi-draw before adding compaction. Debug run on Sponza (user-reported, 2026-11-29): rendering unchanged, and with GPU culling **draw API calls went from one per surface to 1**, because every Sponza surface shares one pipeline and one index buffer (the loader uploads one shared buffer per model). Timings are not recorded: RelWithDebInfo CPU record and GPU Geometry times for the three modes are still pending.
- [x] Compaction for opaque runs: per-run counters (`runCountBuffer`, device-local, cleared with `vkCmdFillBuffer` each dispatch like the stats buffer) and per-run output ranges whose capacity equals the run length, so overflow cannot occur and no visible work can be dropped. `drawIndirectCount` is a required feature.
- [x] Compute dependencies: clear → compute for the counters; compute write → draw-indirect read covers the compacted records, the count buffer and the in-place records; compute write → copy and copy → host cover the stats readback.
- [x] Transparent ordering: transparent surfaces are **not** compacted. They keep fixed slots and `instanceCount` 0/1 so back-to-front order survives; atomic compaction would scramble it. Opaque order inside a run changes between frames, which is safe because the depth test decides opaque visibility.
- [x] Shared layouts: `GPUCullData`, `GPUCullWorkItem`, `GPUCullPushConstants` and `GPUObjectData` are defined once in `shaders/gpu_shared.h`, included by C++ and Slang. `GPUObjectData` holds device addresses, which `basic.slang` casts to typed pointers.

### Acceptance

Batching/compaction preserves the accepted rendering behavior and is compared with the direct and fixed-slot references. Unsupported features are handled explicitly; do not assume all devices support the preferred path.

This stage is optional if profiling shows no useful gain. A more complex implementation that does not help is not a better completion state.

### Persistent GPU scene

- [x] Object table and rebuild trigger: `rebuildGpuScene` calls `GpuScene::rebuild`, which builds one `GpuSceneObject` per (MeshNode, surface), with object ID = table index. It runs only when the scene structure changes (`sceneStructureVersion`: a model is loaded or replaced), after waiting for the device to go idle.
- [x] Persistent object buffer and dirty transform upload: `objectBuffer`, `cullDataBuffer` and `opaqueWorkBuffer` are device-local and built with the table. `markTransformsDirty` marks a node and its subtree; `GpuScene::flushDirty` uploads only those objects through a per-frame staging buffer, with barriers before and after the copy.
- [x] Shader-side world bounds and command generation: `shaders/frustum_cull_comp.slang` computes world bounds from `objects[id]` and `cullData[id]` and writes the complete draw commands; the CPU writes no per-surface records.
- [x] Transparent-only per-frame CPU work: the CPU sorts and uploads only transparent object IDs (4 bytes each) and builds transparent runs. The CPU reference path (`CullMode::Cpu`/`None`) iterates the same table and issues one direct draw per surface.

RelWithDebInfo timings before and after this change are still pending; no performance claim is made.

## 8. Milestone E: evaluate cost and simplify

Use an explicitly optimized profile for performance, not Debug validation timings. The configured profiles share `bin/`: never build them concurrently or overwrite a running renderer, and follow the project profile/relink procedure.

Compare at least a small scene, many candidates with high visibility, and many candidates with low visibility. Keep scene, camera path, resolution, settings, build flags, and presentation pacing controlled. Warm up and report repeated measurements/variability.

Record CPU culling/recording time, GPU culling cost, total GPU/frame time, submission counts, memory, and relevant visual correctness. Do not infer total frame improvement from fewer draw calls or a faster isolated pass. Capture/readback instrumentation can change timing.

Possible targeted improvements after evidence:

- Cache world bounds when world transforms or geometry change; parent updates must invalidate descendants.
- Track dirty object uploads per frame slot so all copies eventually become current.
- Compare the eight-corner reference with the affine absolute-matrix bounds formula.
- Tune compute workgroup/data layout only after identifying a bottleneck.

Keep useful reference/debug modes intentionally; remove abandoned paths and temporary instrumentation. Do not grow this into a general renderer rewrite.

## 9. Verification workflow for future sessions

The user prefers short, evidence-first iterations:

1. Explain the scoped change and identify its key invariant.
2. Implement scaffolding/CMake/test setup automatically for function exercises; leave internals to the user unless implementation is explicitly requested.
3. Keep related reusable functions in the shared header/source pair and all exercise checks in the existing runner. Do not create files or targets per tiny function.
4. Run focused builds/automated checks.
5. Explain what changed and give short manual test steps. Let the user run the app and report results.
6. Diagnose with validation output, counters, targeted terminal logs, or a debugger. Add logging only for a specific question.
7. Avoid lengthy automated screenshot/window/mouse sessions unless requested or agreed necessary. If a spatial illustration helps, use a geometric PNG; SVG blocks did not display reliably in this client.
8. Report build, runtime/visual, validation, and performance separately. Mark unobserved checks as pending, not passed. Do not rerun a user-reported failure merely to confirm it.

Use `renderer-check`, `vulkan-review`, and `windows-native-check` as applicable. Native LSP has returned stale references in this environment; verify locations and use source inspection when the index is unreliable, without claiming complete semantic coverage.

The assistant may delegate sufficiently scoped routine work to the configured GPT Luna `routine` worker, but retains architecture, correctness-sensitive decisions, and integration. Direct chat replies use the selected chat model; do not promise an automatic per-message model switch.

## 10. Future-session starter prompt

> Continue `docs/FRUSTUM_CULLING_ROADMAP.md`. First inspect current code and identify the next unfinished milestone; do not assume this snapshot is still current. Keep the scope to one milestone. I am learning rendering/engine engineering: provide scaffolding and tests, let me implement the central learning slice, and review my reasoning. Reuse `shared/rendering_math.*` and the combined exercise runner. Run focused automated checks, then let me test the app; no lengthy screenshot automation. Preserve validation diagnostics and report unverified scenarios. Milestone A is closed by user decision. GPU fixed-slot culling (Milestone C) is implemented but unvalidated: review its Debug validation log and compare CPU/GPU counts at a fixed pose before starting Milestone D batching, which is optional and measurement-driven.

## 11. Completion record

Update this section as evidence is obtained:

- CPU implementation and shared tests: **implemented; 111 checks passed; Milestone A closed by user decision (checklist not completed)**.
- Integrated culling runtime: **user reported working; counters exercised; fixed-pose equivalence not established in the interrupted automated comparison**.
- Zero-extent window fix: **Debug build passed; user reported recovery; the 2026-11-29 Debug session closed normally (exit code 0) with no VUID errors**.
- CPU-generated indirect drawing: **implemented and user-tested; the separate mode was later removed in favor of GPU culling**.
- GPU fixed-slot visibility: **implemented; Debug build passed; 2026-11-29 Debug session: fixed-pose CPU/GPU counts matched (48 culled / 457), normal shutdown, no VUID errors. Log contained only a loader duplicate-layer warning (VK_LAYER_MSFT_driver_sorting, ARM64 machine) and best-practices Performance warnings about small dedicated buffer/image allocations (unrelated to culling, not suppressed). The user then reported checking the all-visible and all-hidden poses as fine (counts not recorded). Milestone C closed by user decision; per-surface comparison not done**.
- Object-data buffer, firstInstance object IDs and multi-draw batching (Milestone D steps 1-3): **implemented; Debug build passed; user-reported rendering unchanged on `structure_mat.glb` and Sponza; Sponza GPU culling records 1 API draw call; Debug validation log for these changes not reviewed; no timings**.
- Opaque compaction with indirect count: **implemented; Debug build and SPIR-V validation passed; user-run Debug session on Sponza (2026-11-29): rendering looked right, CPU/GPU culled counts matched, no VUID lines in the log. Not covered: `structure_mat.glb` (multiple runs) and transparent content with compaction were not separately recorded; no timings**.
- Optimized performance comparison: **not recorded**.
- Persistent GPU scene (object table, dirty transform upload, shader-side bounds and commands): **implemented; Debug build and SPIR-V validation passed; user-run Debug on Sponza (2026-11-29): rendering unchanged in all modes, gizmo edits correct, CPU/GPU counts match, load/reload fine, no VUID lines; no timings**.
- Readability refactor (GpuScene/GpuCuller extraction, shared binding constants and GPUObjectData, helper dedup): **implemented; Debug build passed; user-run Debug on Sponza (2026-11-29): rendering unchanged, CPU/GPU counts match, no VUID lines**.
