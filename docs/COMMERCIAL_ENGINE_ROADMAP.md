# Commercial-engine roadmap

The goal is to turn `vk-playground` from an imported-model viewer into a small editor that can assemble, save, relight, and revisit a scene. Keep the existing forward renderer and explicit frame sequence. Add new infrastructure when a feature needs it, not as a prerequisite for every feature.

This is a feature roadmap, not an implementation status report. See the [project README](../README.md) for supported workflows and the [GPU culling roadmap](FRUSTUM_CULLING_ROADMAP.md) for visibility work. The starting points below refer to the code: the editor already has a scene tree, transform gizmos, and GPU timing; [GPU frustum culling and opaque indirect-count draws](../src/gpu_culler.cpp) already exist. **File → Load** currently calls the Assimp-backed `loadModel`; the separate fastgltf path is not wired into the menu.

## Start here: one asset, two placements, one saved scene

1. **Fix structural import.** Give the editor one importer entry point and route `.gltf` / `.glb` through fastgltf after exercising the cutover cases below. Preserve the intended glTF scene roots, hierarchy, local matrices, and repeated mesh references.
2. **Separate assets from placements.** Import one asset, place it twice, and select and move either placement root with the existing scene tree and gizmo. Share mesh/material resources, not mutable node transforms. Add duplicate/delete and record a completed drag as one undoable edit.
3. **Save and reopen.** Store a versioned scene document containing one project-relative asset reference and two independently identified placements. Open it in a fresh process. A failed open must leave the current scene intact; prompt before abandoning unsaved edits.

**Acceptance:** Use a GLB containing a transformed, meshless parent and two children that reference the same mesh at different local transforms. Move the duplicate and confirm that both of its children follow while the original stays put. Undo/redo the drag and test delete/undo. Reopen the saved scene and compare the arrangement in **None** and **GPU frustum** modes. The source GLB is unchanged. No viewport picker, PBR, shadows, HDRI, or asset browser is required to pass this milestone.

## Features in priority order

### 1. Saveable scene assembly and undo

**Workflow:** Arrange multiple copies of the same prop, undo edits, and reopen the level without modifying the source asset.

**Build:** Put a CPU-side scene document above the imported hierarchy in [scene.h](../src/scene.h). Give placements durable IDs, asset references, and full parent-relative affine matrices. Keep display names, runtime pointers, and GPU surface-table indices out of serialized identity. Start with placement-root editing; arbitrary per-child overrides, prefab inheritance, and a general component framework are not required. Route drag, duplicate, delete, undo, and redo through scene edit operations. Pair a drag's initial and final matrix at gesture boundaries rather than recording every mouse update. Stage document loading before publishing the new scene; use a schema version so unsupported files fail clearly. Keep camera/editor preferences separate from authored transforms unless the document explicitly stores a scene camera.

**Done when:** The first milestone above passes, including independent placement, full-matrix round-trip, and undo/redo after structural edits.

### 2. Viewport selection and precise placement

**Workflow:** Find and frame an object, select it on screen, and place it precisely without hunting through the tree.

**Build:** Start with **Frame Selected** using the union of transformed descendant bounds, so a meshless or off-center root frames its contents. Then add numeric edits and translation/rotation snapping through the same transform edit operation as the gizmo. For picking, a CPU ray against surface bounds is a useful prototype, not pixel-accurate selection. For frontmost opaque selection, render an integer ID target using the scene's depth/coverage rules and resolve a click through a frame-slot readback rather than blocking the frame. Convert the clicked pixel using the actual scene blit and render extent; reject clicks captured by docks, popups, or gizmos. Resolve the result against the scene generation that rendered it and map the draw ID back to a durable placement ID from #1. Sync tree selection and add a viewport highlight. Start with opaque meshes; when cutouts are added, share their coverage rule with the pick pass.

**Done when:** An overlapping pair selects the visible object, a meshless root frames its descendants, and resize, docking, render scale, and scene replacement don't produce incorrect picks.

### 3. Safe reimport, diagnostics, and asset relinking

**Workflow:** Revise a source model or texture without losing placements or rebuilding the scene by hand.

**Build:** Distinguish **Import asset**, **Place asset**, and **Reimport asset**. Give assets project-relative references and stable asset identities; track external texture dependencies. Use the existing Files pane first: show importer, unsupported data, missing dependencies, and the last import result. Offer relink for moved files. Stage a replacement and publish it only on success; don't change placement IDs or local transforms. Keep CPU decoding separate from GPU resource creation so it can move off the UI thread when import latency warrants it. Before sustained reimport/unload, address the [monotonically allocated bindless slots](../src/vk_engine.cpp): retire slots only after all GPU users have finished, not when a lookup entry is erased. Add a searchable asset browser, thumbnails, and drag-to-place after the core workflow is useful.

**Done when:** Changing a source texture updates two placements without moving them; a missing source can be relinked; a failed import leaves the last good asset visible. Repeated replacement does not consume descriptor capacity indefinitely.

### 4. glTF physically based materials

**Workflow:** Imported materials look like the authored materials rather than variations of a single diffuse shader.

**Build:** After structural import is reachable, make the [glTF material data](../src/vk_loader.cpp) and [mesh shader](../shaders/basic.slang) agree on a metallic-roughness contract. Apply base-color and metallic/roughness factors and texture channels first under controlled direct light. Treat color and emissive textures as color data and normals, roughness, metalness, and occlusion as linear data. Add tangent-space normals, emissive, and occlusion with defined missing-map behavior. Distinguish `OPAQUE`, `MASK`, and `BLEND`: apply cutoff to masked fragments, and replace the additive behavior with appropriate alpha blending for blended materials while keeping depth testing and back-to-front ordering. Keep the existing bindless texture and object-table model. An editable material inspector or per-placement overrides can follow once the shader honors those fields; overrides must not mutate a shared asset.

**Done when:** Reference assets show distinct metal and dielectric response, texture/factor combinations, normal and emissive detail, clean cutouts, and meaningful partial alpha in both the CPU and GPU draw paths.

### 5. Directional sun shadows

**Workflow:** The existing sun gives assembled objects contact and depth cues.

**Build:** Record a depth-only directional shadow pass before lit geometry. Fit one light-space projection to a bounded test area, expose bias/filter controls, and sample the result in the forward shader. Select casters for the light's volume, not from the camera's visible list. Keep editor guides out of the caster list. Start with opaque casters; apply the same alpha test as #4 when adding cutout casters. Add cascades only when one map cannot cover the target range at the required quality.

**Done when:** Rotating the sun moves a filtered shadow, and an off-camera caster still shadows a visible receiver. Check acne and detached-looking shadows at representative angles.

### 6. Placeable point and spot lights

**Workflow:** Light an interior by placing, duplicating, and adjusting fixtures in the editor.

**Build:** Add light records to the scene document with transforms, color, intensity, range, and spot cone angles as appropriate. Expose them in the scene tree and inspector. Upload a bounded GPU light list and evaluate it in the existing forward shader using #4's material model. Start without local-light shadows; add clustered light assignment only if a measured many-light scene warrants it. Import `KHR_lights_punctual` after authored lights work end to end.

**Done when:** A point and a spot light survive save/reopen, and edits to range, intensity, and cone visibly behave as expected. For a look-development-first project, do #7 before this feature.

### 7. HDR environment lighting, reflections, and exposure

**Workflow:** Light an object with an HDRI and see the same environment in the sky and material response.

**Build:** Replace the screen-space background for this mode with a camera-oriented HDR environment. Generate or load diffuse irradiance and roughness-prefiltered specular data with the BRDF terms that #4 needs. Apply a single environment rotation to the background and lighting. Add exposure in EV before the [tone-map pass](../shaders/post_process_comp.slang); compare the existing curve with a filmic option before adding optional bloom or auto-exposure. HDR lighting does not require HDR monitor output, and scene exposure should not affect ImGui.

**Done when:** One HDRI can be loaded and rotated, diffuse fill and reflections follow it, rough surfaces reflect more broadly than polished ones, and exposure changes the scene without changing editor text.

### 8. Viewport anti-aliasing

**Workflow:** Thin edges and repeated details remain readable at normal editor viewport sizes.

**Build:** Start with an optional spatial AA pass on scene color before ImGui. Compare fixed-camera images and motion at the same resolution and render scale; don't mistake blur for better detail. If temporal AA is warranted, add jittered projection, motion vectors, history reprojection/rejection, and reset rules for resize, render-scale change, camera cut, and scene replacement. Keep gizmo and picking coordinates aligned with the rendered viewport.

**Done when:** A toggle improves thin silhouettes without softening the UI. A later temporal version must reduce shimmer in motion without persistent trails or stale history after a reset.

### 9. Skeletal animation and clip preview

**Workflow:** Import a character, preview an animation, and inspect what it does from the editor camera.

**Build:** Extend the fastgltf path with skins, inverse bind matrices, vertex joint indices/weights, and animation channels. Keep clip data shared but playback time and joint transforms per placement. Evaluate poses and feed the joint palette to vertex skinning. Start with one clip, play/pause, loop, and scrub; defer blending and state machines. Provide conservative animated bounds so a character moving outside its bind-pose bounds is not falsely culled.

**Done when:** A skinned reference asset can be scrubbed and looped and remains correctly visible near the frustum edge in both culling modes.

### 10. Screen-size mesh LOD

**Workflow:** A dense scene reduces detail on distant props without flicker or a detectable change in the authored scene.

**Build:** First measure a representative level using the existing Stats and GPU timing in an optimized build. If visible geometry is expensive, give surfaces authored or generated alternate index ranges and pick a level using projected size. Start with LODs sharing the same index buffer, so the [existing indirect draw runs](../src/gpu_scene.h) still apply. Add hysteresis and an LOD debug display; keep full-detail mode as a reference. If hidden geometry, not visible triangle count, dominates, evaluate conservative reversed-Z Hi-Z occlusion as a separate project rather than treating LOD as the fix.

**Done when:** Three LODs on repeated props cut the visible triangle count on a repeatable camera path, don't flicker around thresholds, and deliver a measured benefit against full detail.

## Code improvements that support the roadmap

| Priority | Change and scope | Invariant and proof |
|---|---|---|
| 1 | **Own format dispatch in the loader.** Replace the [UI's direct `loadModel` call](../src/app/ui.cpp) with one importer entry point. Match `.gltf` / `.glb` case-insensitively and keep Assimp for the other formats. Before the cutover, validate glTF scene-root selection rather than taking every parentless node, resolve external image URIs relative to the model, and handle non-indexed triangles. Diagnose unsupported primitives instead of assuming they are indexed triangles. | Keep the file's shared mesh buffers and don't publish failed imports. Use an embedded GLB, an external-texture `.gltf` opened from a different working directory, a GLB with multiple scenes, a non-indexed primitive, and one existing Assimp format. |
| 2 | **Make background ownership explicit.** The [frame](../src/vk_engine.cpp) writes a computed background that geometry then clears. Use a clear without a background dispatch for charcoal mode; for gradient/sky, load the compute result with color-attachment read/write access and the correct reused-image dependency. | Keep reversed-Z depth, guide ordering, and synchronization with the previous tone-map read. Toggle modes in empty and populated scenes and inspect resize and validation through shutdown. Measure the GPU cost separately if useful. |
| 3 | **Centralize transform commits.** Have the [gizmo](../src/app/transform_gizmo.cpp) propose a local matrix. One edit operation applies it, refreshes descendants, and marks their [GPU transforms](../src/gpu_scene.cpp) dirty. | Keep full affine matrices, reject edits under a singular parent, and keep staging/barriers in `GpuScene`. Edit a rotated or scaled parent and compare descendant placement across None, CPU, and GPU modes and after an edit that changes scene structure. |
| 4 | **Invalidate file metadata by revision.** Instead of scanning paths and locking weak references every UI frame, expose a read-only structural revision and rebuild the cache on revision changes. | Same-path replacement still invalidates; failed import and transform-only edits do not. Exercise two equal basenames in different directories and keep selection from retaining destroyed assets. This is simpler invalidation, not a claimed frame-rate improvement. |
| 5 | **Evaluate reusing opaque draw order on CPU/None paths.** Keep the opaque IDs already sorted on scene rebuild and filter them in that order instead of sorting visible IDs every frame. | Keep object IDs and transparent camera-dependent order unchanged. Compare output and visible counts, then benchmark geometry-record time on both mostly visible and mostly culled scenes before taking the optimization. |

## Verification and scope guardrails

- **Rendering and import changes:** use the [Debug renderer check](../.omp/skills/renderer-check/SKILL.md). Exercise the specific feature, inspect the viewport or screenshots, and close normally. Report build, visual/runtime, and Vulkan validation separately. A build or launch alone is not visual evidence.
- **Performance changes:** use RelWithDebInfo with the same scene, camera path, resolution, render scale, present mode, and warmup. Record relevant CPU time, GPU pass time, and draw/triangle counts. For import latency, measure decode, upload fence wait, and GPU-scene rebuild separately before changing lifetime ownership.
- **Avoid a broad rewrite first:** keep the explicit frame sequence and existing CPU/GPU comparison modes. Keep the [upload completion wait](../src/upload_batch.cpp) and GPU-table rebuild wait until a replacement has an explicit resource-retirement contract and a measured reason. New passes don't require a render graph; more lights don't require clustered shading on day one.
