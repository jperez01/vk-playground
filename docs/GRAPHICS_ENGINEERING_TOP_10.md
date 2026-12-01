# Top 10 Features to Impress a Graphics Engineer (and Maximize Learning)

This guide reviews `vk-playground` from the perspective of a senior/staff graphics engineer evaluating a portfolio renderer, and lays out the **top 10 high-impact features** to build next—each paired with concrete hook points in this codebase and open-source reference implementations to study.

---

## Current Baseline: What Already Stands Out

`vk-playground` is already well past a standard tutorial renderer:

- **Modern Vulkan 1.3 core:** `dynamicRendering`, `synchronization2`, timeline semaphores (`FRAME_OVERLAP = 2`), `VK_EXT_swapchain_maintenance1` per-present retirement fences, and push descriptors in [`src/vk_engine.cpp`](../src/vk_engine.cpp).
- **Shared C++/Slang ABI:** Single-source struct definitions with `static_assert` size/offset verification in [`shaders/gpu_shared.h`](../shaders/gpu_shared.h).
- **BDA vertex/material pulling & bindless textures:** Typed device pointers (`Vertex*`, `GPUGLTFMaterial*`) and a `PARTIALLY_BOUND` + `UPDATE_AFTER_BIND` global texture array in [`shaders/basic.slang`](../shaders/basic.slang) and [`shaders/input_structures.slang`](../shaders/input_structures.slang).
- **GPU-driven frustum culling & compaction:** Compute culling with `vkCmdDrawIndexedIndirectCount` per opaque `(pipeline, indexBuffer)` run and order-preserving `instanceCount = 0/1` indirect draws for sorted transparents in [`src/gpu_culler.h`](../src/gpu_culler.h) and [`shaders/frustum_cull_comp.slang`](../shaders/frustum_cull_comp.slang).
- **Async asset streaming & BCn DDS compression:** Worker-thread decoding via Taskflow, staged upload budgets, placeholder descriptor retargeting in [`src/asset_streamer.h`](../src/asset_streamer.h), and BC1–BC5/BC7 mip parsing in [`src/model/dds.h`](../src/model/dds.h).
- **GPU profiling & debug instrumentation:** Per-pass timestamp queries and RenderDoc/Nsight debug labels in [`src/gpu_profiler.h`](../src/gpu_profiler.h).

---

## Pre-Flight: 3 Quick Fixes Before Adding New Features

A graphics engineer reading the code will spot three small bugs right away. Fixing these first (~30 minutes) protects your credibility before building larger systems:

1. **Background compute output is immediately cleared:** [`VulkanEngine::recordGeometryPass`](../src/vk_engine.cpp#L394-L396) passes `&clearValue` to `vkinit::attachmentInfo`, setting `VK_ATTACHMENT_LOAD_OP_CLEAR` on `drawImage` and wiping out the sky/gradient written moments earlier in [`recordBackgroundPass`](../src/vk_engine.cpp#L333-L355). Use `nullptr` (`VK_ATTACHMENT_LOAD_OP_LOAD`) when a background compute effect runs, or skip the compute pass when clearing to solid charcoal.
2. **Transparent pipeline uses additive blending instead of alpha blending:** [`MeshPipelines::buildPipelines`](../src/vk_engine.cpp#L1359) calls `enableBlendingAdditive()` rather than standard `SRC_ALPHA` / `ONE_MINUS_SRC_ALPHA` alpha blending (`enableBlendingAlphablend()`).
3. **Unclamped Lambertian fallback & incomplete glTF PBR wiring:** [`shaders/basic.slang`](../shaders/basic.slang#L121) computes `dot(lightDir, normalize(input.outNormal))` without `saturate(...)` on the non-PBR branch (producing negative HDR values!), ignores `materialData.colorFactors`, and [`loadGltf` in `src/vk_loader.cpp`](../src/vk_loader.cpp#L252-L302) does not wire normal, occlusion, or emissive textures or set `MATERIAL_FLAG_PBR_TEXTURES`.

---

## Top 10 Features to Implement

### 1. Two-Phase GPU Occlusion Culling with a Reversed-Z Hi-Z Pyramid

- **Where it hooks in:** Extends [`GpuCuller`](../src/gpu_culler.h) and [`shaders/frustum_cull_comp.slang`](../shaders/frustum_cull_comp.slang), which currently perform frustum culling only.
- **What to build:**
  1. Maintain a persistent GPU bitmask/array of objects visible in frame $N - 1$.
  2. **Phase 1 (Early):** Frustum-cull and draw *only* last frame's visible occluders into `depthImage`.
  3. **Hi-Z Pyramid:** Build a conservative `min`-depth mip chain (since depth is reversed-Z `[1, 0]`, farthest depth is `min`, not `max`!) from `depthImage` in a single compute dispatch using subgroup reductions (AMD SPD style) and a `VK_SAMPLER_REDUCTION_MODE_MIN` sampler.
  4. **Phase 2 (Late):** Frustum-cull *all* candidates; project each surviving AABB to screen space, pick the Hi-Z mip where the box covers at most $2 \times 2$ texels, and emit a second `vkCmdDrawIndexedIndirectCount` pass for newly disoccluded objects ( plus update the visibility bitmask for frame $N + 1$).
- **Why it impresses & what you learn:** Naive single-pass Hi-Z uses stale depth and suffers 1-frame disocclusion popping around corners. Two-phase occlusion culling is how modern AAA engines (Unreal, Frostbite) achieve zero-popping occlusion, and scenes like `Bistro_v5_2` will show dramatic GPU triangle reductions in `GpuProfiler`.
- **Examples & References:**
  - **Code:** [zeux/niagara (`src/shaders/drawcull.comp.glsl` & `depthreduce.comp.glsl`)](https://github.com/zeux/niagara) — Arseny Kapoulkine's clean Vulkan implementation of two-phase GPU culling and reversed-Z depth pyramid reduction.
  - **Code:** [GPUOpen-Effects/FidelityFX-SPD](https://github.com/GPUOpen-Effects/FidelityFX-SPD) — Single-Pass Downsampler using shared memory and wave/subgroup intrinsics.
  - **Article:** [ Vulkan Guide — GPU-Driven Rendering & Depth Pyramids](https://vkguide.dev/docs/gpudriven/compute_culling/) and [RasterGrid — Hierarchical-Z Map Based Occlusion Culling](https://www.rastergrid.com/blog/2010/10/hierarchical-z-map-based-occlusion-culling/).

---

### 2. Compute-Generated Split-Sum IBL + Multiscattering PBR

- **Where it hooks in:** Replaces the hardcoded hemisphere ambient `lerp` in [`shaders/basic.slang`](../shaders/basic.slang#L95) and procedural starfield in [`shaders/sky_comp.slang`](../shaders/sky_comp.slang).
- **What to build:**
  1. Load equirectangular `.hdr` / `.exr` environment maps and convert to a `R16G16B16A16_SFLOAT` cubemap in compute, rendered as a view-aligned skybox in the background pass.
  2. Project diffuse irradiance onto **Order-2 Spherical Harmonics (9 `float3` coefficients)** via parallel compute reduction (or convolve a small $32 \times 32$ irradiance cubemap).
  3. Convolve a roughness-indexed GGX specular prefiltered cubemap mip chain using Hammersley quasi-Monte Carlo importance sampling + mip-level PDF filtering to suppress fireflies.
  4. Generate a 2D split-sum BRDF LUT (`R16G16_SFLOAT`)—and optionally a Kulla-Conty multiscattering energy-compensation term so rough metals preserve energy instead of turning dark.
- **Why it impresses & what you learn:** Nothing improves visual fidelity faster than physically grounded Image-Based Lighting. Implementing it in compute teaches Monte Carlo integration, importance sampling, Spherical Harmonics, and microfacet energy conservation.
- **Examples & References:**
  - **Code:** [SaschaWillems/Vulkan — `examples/pbribl` & `examples/pbrtexture`](https://github.com/SaschaWillems/Vulkan/tree/master/examples/pbribl) — Complete Vulkan cubemap prefiltering and split-sum BRDF LUT pipeline.
  - **Theory & Reference Shader Math:** [Google Filament — Physically Based Rendering Guide](https://google.github.io/filament/Filament.html) — Industry-standard reference on split-sum IBL, SH irradiance, and multiscattering compensation.
  - **Tutorial:** [LearnOpenGL — Specular IBL](https://learnopengl.com/PBR/IBL/Specular-IBL) — Step-by-step derivation of the Epic Games (Karis 2013) split-sum approximation.

---

### 3. Hybrid Shadows: Stabilized Cascaded Shadow Maps (CSM) + `VK_KHR_ray_query`

- **Where it hooks in:** Feeds direct sunlight visibility into [`shaders/basic.slang`](../shaders/basic.slang#L93) and reuses the `Vertex*` BDA pointers in [`shaders/gpu_shared.h`](../shaders/gpu_shared.h#L94).
- **What to build:**
  1. **Raster CSM (Baseline):** Partition the view frustum logarithmically into 3–4 cascades (`D32_SFLOAT` 2D array texture). Fit bounding spheres per cascade and **snap light-space orthographic origins to shadow-map texel increments** so shadows never swim when panning the camera. Cull shadow casters on the GPU per cascade (including off-screen casters upstream toward the sun), and filter with Vogel-disk PCF + normal-offset bias.
  2. **Inline Ray Queries (`VK_KHR_ray_query` Toggle):** Build one BLAS per unique `GPUMeshBuffers` directly from your existing vertex/index device addresses, and rebuild/update one TLAS over `GpuScene` instances. Use Slang `RayQuery` inline in `basic.slang` for pixel-accurate contact shadows (or full ray-traced sun shadows) plus 1–2 SPP cosine-weighted Ray-Traced Ambient Occlusion (RTAO)—with zero Shader Binding Table boilerplate.
- **Why it impresses & what you learn:** Stabilized CSM tests your command of coordinate spaces, precision, and shadow acne vs. peter-panning; adding `VK_KHR_ray_query` alongside it demonstrates fluency in Vulkan's hardware RT acceleration structures and lets you compare raster vs. RT cost in `GpuProfiler`.
- **Examples & References:**
  - **Code (CSM):** [SaschaWillems/Vulkan — `examples/shadowmappingcascade`](https://github.com/SaschaWillems/Vulkan/tree/master/examples/shadowmappingcascade) and [TheRealMJP/Shadows](https://github.com/TheRealMJP/Shadows) (gold-standard C++/HLSL reference for cascade stabilization, biasing, and filtering).
  - **Code (Ray Query):** [KhronosGroup/Vulkan-Samples — `samples/extensions/ray_queries`](https://github.com/KhronosGroup/Vulkan-Samples/tree/main/samples/extensions/ray_queries) and [nvpro-samples/vk_raytracing_tutorial_KHR (`ray_query`)](https://github.com/nvpro-samples/vk_raytracing_tutorial_KHR/tree/master/ray_tracing_rayquery).

---

### 4. Render Graph with Automatic `synchronization2` Barriers & Transient Aliasing

- **Where it hooks in:** Replaces hand-authored `vkutil::transitionImage` calls across [`VulkanEngine::draw()`](../src/vk_engine.cpp#L333-L535).
- **What to build:**
  1. Let each pass declare virtual resource handles it reads/writes along with `VkPipelineStageFlags2`, `VkAccessFlags2`, and `VkImageLayout` (or infer layouts from usage).
  2. Compile the DAG each frame: topologically sort passes, strip passes whose outputs don't contribute to `swapchain` or persistent history/readbacks, and synthesize minimal batched `VkDependencyInfo` (`vkCmdPipelineBarrier2`) calls before each pass.
  3. Compute first-use and last-use pass indices for frame-local transient targets (Hi-Z, shadow cascades, bloom mips, velocity) and alias non-overlapping `VmaAllocation` blocks (`vmaCreateAliasingImage2`).
- **Why it impresses & what you learn:** Manual Vulkan barriers break down rapidly once a renderer grows past 5 passes. Building a Render Graph (and proving it clean under `VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT`, which you already enable in Debug!) is one of the highest-signal systems architecture topics in graphics interviews.
- **Examples & References:**
  - **Article & Code:** [Hans-Kristian Arntzen (themaister) — *Render graphs and Vulkan — a deep dive*](https://themaister.net/blog/2017/08/15/render-graphs-and-vulkan-a-deep-dive/) and [`Granite` (`vulkan/render_graph.cpp`)](https://github.com/Themaister/Granite).
  - **GDC Talk:** [Yuriy O'Donnell — *FrameGraph: Extensible Rendering Architecture in Frostbite* (GDC 2017)](https://www.gdcvault.com/play/1024612/FrameGraph-Extensible-Rendering-Architecture-in).
  - **Code:** [Traverse-Research/gpu-allocator / RenderGraph patterns in `EmbarkStudios/kajiya`](https://github.com/EmbarkStudios/kajiya).

---

### 5. Visibility Buffer Rendering (Deferred Compute Material Resolve)

- **Where it hooks in:** Builds directly on your BDA vertex pulling, `GPUGLTFMaterial*` pointers, and bindless `globalTextures[]` in [`shaders/basic.slang`](../shaders/basic.slang#L17-L34).
- **What to build:**
  1. Add a Visibility Buffer render mode where opaque geometry outputs only a packed `uint2(objectId, SV_PrimitiveID)` (`VK_FORMAT_R32G32_UINT`, or bit-packed `R32_UINT`) + reversed-Z depth—no UV, normal, or material varyings!
  2. In a full-screen compute resolve shader, read `(objectId, primId)`, fetch the 3 indices and `Vertex` records via BDA, project to clip space, and compute perspective-correct barycentric coordinates and analytical screen-space partial derivatives (`ddx`/`ddy` for `Texture2D.SampleGrad`).
  3. Evaluate full PBR + IBL + shadows once per visible pixel, with zero $2 \times 2$ quad-overdraw helper-lane shading waste on dense sub-pixel triangles.
  4. Reuse the visibility buffer for **1-pixel GPU readback viewport picking**, upgrading [`src/app/scene_picking.h`](../src/app/scene_picking.h) from OBB raycasts to exact triangle/cutout accuracy.
- **Why it impresses & what you learn:** Visibility buffers are replacing traditional fat G-buffers in modern engines (Unreal Nanite, Frostbite, The Forge) because memory bandwidth scales poorly compared to ALU. Deriving analytical barycentric gradients for mipmap selection in compute teaches deep rasterization math.
- **Examples & References:**
  - **Paper:** [Burns & Hunt (2013) — *The Visibility Buffer: A Cache-Friendly Approach to Deferred Shading* (JCGT)](https://jcgt.org/published/0002/02/04/).
  - **Code:** [ConfettiFX/The-Forge — `Examples_3/Visibility_Buffer`](https://github.com/ConfettiFX/The-Forge/tree/master/Examples_3/Visibility_Buffer) — Production-grade multi-API Visibility Buffer sample.
  - **Article & Code:** [János Turánszki — *Visibility Buffer Rendering with Material Graphs* (Wicked Engine)](https://wickedengine.net/2024/03/visibility-buffer-rendering-with-material-graphs/) & [turanszkij/WickedEngine](https://github.com/turanszkij/WickedEngine).
  - **Article:** [filmicworlds (John Hable) — *Visibility Buffer Rendering with Material Graphs*](http://filmicworlds.com/blog/visibility-buffer-rendering-with-material-graphs/).

---

### 6. Meshlets, Task/Mesh Shaders (`VK_EXT_mesh_shader`) & Cluster LOD

- **Where it hooks in:** Extends asset import in [`src/vk_loader.cpp`](../src/vk_loader.cpp) and adds `CullMode::Meshlet` alongside `None`, `Cpu`, and `Gpu` in [`src/vk_engine.h`](../src/vk_engine.h#L39-L43).
- **What to build:**
  1. Integrate [`meshoptimizer`](https://github.com/zeux/meshoptimizer) during import/streaming (`meshopt_buildMeshlets` + `meshopt_computeMeshletBounds`) to partition meshes into 64-vertex / 124-triangle meshlets with bounding spheres and backface normal cones, plus discrete or cluster LOD chains (`meshopt_simplify`).
  2. Dispatch **Task Shaders** (`[shader("amplification")]` in Slang) where each lane tests one meshlet against the frustum, normal cone (`dot(viewDir, coneAxis) >= coneCutoff`), and Hi-Z pyramid, compacting surviving meshlet indices into group payload memory via `WavePrefixCountBits` before calling `DispatchMesh`.
  3. Emit vertices and primitive indices in the **Mesh Shader** (`[shader("mesh")]` in Slang), with a debug visualization mode coloring each meshlet by `hash(meshletId)`.
- **Why it impresses & what you learn:** Keeping `CPU Direct`, `GPU IndirectCount`, and `Task + Mesh Shader` as live runtime toggles measured by `GpuProfiler` turns `vk-playground` into an interactive showcase of the last 15 years of GPU geometry evolution.
- **Examples & References:**
  - **Code:** [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) & [zeux/niagara (`src/shaders/meshlet.task.glsl` & `meshlet.mesh.glsl`)](https://github.com/zeux/niagara).
  - **Code:** [KhronosGroup/Vulkan-Samples — `samples/extensions/mesh_shader_culling`](https://github.com/KhronosGroup/Vulkan-Samples/tree/main/samples/extensions/mesh_shader_culling) and [nvpro-samples/vk_meshlet_cadscene](https://github.com/nvpro-samples/vk_meshlet_cadscene).
  - **Article:** [Arseny Kapoulkine — *Meshlet size tradeoffs*](https://zeux.io/2023/01/16/meshlet-size-tradeoffs/).

---

### 7. Temporal Anti-Aliasing (TAA) & Temporal Upscaling

- **Where it hooks in:** Exploits your existing `renderScale` decoupling between `drawExtent` and `swapchainExtent` in [`src/vk_engine.cpp`](../src/vk_engine.cpp#L780-L785).
- **What to build:**
  1. Apply a 16-phase Halton `(2, 3)` sub-pixel jitter offset to `sceneData.proj` when rendering geometry (keep an unjittered projection for frustum culling, gizmos, and ray picking!).
  2. Store `prevWorldMatrix` per `GPUObjectData` and `prevViewProj` in `GPUSceneData`; output screen-space motion vectors (`VK_FORMAT_R16G16_SFLOAT`), using closest-depth $3 \times 3$ dilation on silhouettes.
  3. In compute, reproject a full-resolution (`swapchainExtent`) history buffer via a 5-tap Catmull-Rom filter (preventing bilinear blur), convert the current $3 \times 3$ neighborhood to **YCoCg** + perceptual Karis tonemap weights, apply variance clipping/AABB clamping to reject ghosting, and finish with an RCAS contrast-adaptive sharpening pass.
  4. Reset history cleanly on resize, camera cuts, or scene replacement.
- **Why it impresses & what you learn:** Almost all modern real-time rendering (upscalers, RTAO, GI, shadows) relies on temporal accumulation and neighborhood clamping. Rendering `Bistro_v5_2` at `renderScale = 0.67` with sharp, flicker-free specular edges and foliage proves strong command of sampling theory and temporal stability.
- **Examples & References:**
  - **Article:** [Emilio López — *Temporal AA and the Quest for the Holy Trail*](https://www.elopezr.com/temporal-aa-and-the-quest-for-the-holy-trail/) — Best end-to-end practical implementation walkthrough.
  - **GDC Talk & Code:** [Lasse Jon Fuglsang Pedersen (Playdead) — *Temporal Reprojection Anti-Aliasing in INSIDE*](https://github.com/playdeadgames/temporal) and [Karis (2014) — *High-Quality Temporal Supersampling* (SIGGRAPH Advances in Real-Time Rendering)](https://advances.realtimerendering.com/s2014/).
  - **Code:** [TheRealMJP/MSAAFilter](https://github.com/TheRealMJP/MSAAFilter) — Reference implementations of resolve filters, Catmull-Rom reprojection, and temporal clamping.

---

### 8. Clustered Forward Shading for 1,000+ Dynamic Lights

- **Where it hooks in:** Expands [`GPUSceneData`](../shaders/gpu_shared.h#L98-L106) and [`shaders/basic.slang`](../shaders/basic.slang) beyond a single directional sun, while preserving your single-pass forward architecture for both opaque and transparent geometry.
- **What to build:**
  1. Add point and spot light entities (importable via glTF `KHR_lights_punctual` + placeable in the ImGui Scene panel) stored in a device SSBO.
  2. Partition the view frustum into a 3D cluster grid (`16 × 9 × 24` tiles with exponential depth slicing: $z_{\text{slice}} = \lfloor \log(z / z_{\text{near}}) / \log(z_{\text{far}} / z_{\text{near}}) \cdot N_z \rfloor$).
  3. Run a compute pass each frame to test light spheres/cones against cluster AABBs, compacting overlapping light indices into a global index list via `InterlockedAdd`.
  4. Loop over the pixel's cluster light list in `basic.slang` (or the Visibility Buffer resolve), and add a **cluster light-count heatmap** debug view in ImGui.
- **Why it impresses & what you learn:** Lighting `Bistro_v5_2` at night with hundreds of streetlamps and interior lights at >120 FPS—with an interactive cluster heatmap—is quintessential portfolio material and teaches spatial acceleration structures on the GPU.
- **Examples & References:**
  - **Article & Code:** [Angel Ortiz — *A Primer On Efficient Rendering Algorithms & Clustered Shading*](https://www.aortiz.me/2018/12/21/CG.html) & [Angelo1211/HybridRenderingEngine](https://github.com/Angelo1211/HybridRenderingEngine).
  - **Paper:** [Olsson, Billeter & Assarsson (2012) — *Clustered Deferred and Forward Shading* (HPG)](https://www.cse.chalmers.se/~uffe/clustered_shading_preprint.pdf).
  - **SIGGRAPH Talk:** [Tiago Sousa et al. — *Devil is in the Details: idTech 666* (DOOM 2016 Clustered Forward pipeline)](https://advances.realtimerendering.com/s2016/).

---

### 9. Subgroup Luminance Histogram Auto-Exposure, AgX Tonemapping & Dual-Filter Bloom

- **Where it hooks in:** Upgrades [`shaders/post_process_comp.slang`](../shaders/post_process_comp.slang) (currently 3 lines of Reinhard + `pow(1/2.2)`) and removes the redundant `postProcessingImage` + blit hop in [`src/vk_engine.cpp`](../src/vk_engine.cpp#L423-L490).
- **What to build:**
  1. **Histogram Auto-Exposure:** Build a 256-bin log-luminance histogram of `drawImage` using workgroup `groupshared` bins + subgroup reductions, compute a trimmed mean (ignoring the darkest 10% and brightest 5% bins) in a single-workgroup pass, and smoothly adapt exposure over `deltaTime` (with manual EV compensation in ImGui).
  2. **Physically Based HDR Bloom:** Implement Jorge Jimenez's (*Call of Duty: Advanced Warfare*) 13-tap downsample chain (with Karis average on mip 0 to kill sub-pixel fireflies) + 9-tap tent upsample chain, blended linearly (`~2–4%`) into `drawImage` *before* tonemapping.
  3. **AgX Display Transform:** Replace per-channel Reinhard (which desaturates poorly and shifts hues) with **AgX** (or Stephen Hill's RRT+ODT ACES fit) + exact IEC 61966-2-1 sRGB encoding (or an `_SRGB` swapchain view).
- **Why it impresses & what you learn:** Demonstrates that you understand scene-referred vs. display-referred color spaces, shared-memory compute reductions, and modern gamut-preserving filmic transforms.
- **Examples & References:**
  - **Article (Auto-Exposure):** [Bruno Opsenica — *Automatic Exposure Using a Luminance Histogram*](https://bruop.github.io/exposure/) and [Alex Tardif — *als-engine Histogram Exposure*](https://www.alextardif.com/HistogramLuminance.html).
  - **Talk & Tutorial (Bloom):** [Jorge Jimenez — *Next Generation Post Processing in Call of Duty: Advanced Warfare* (SIGGRAPH 2014)](https://www.iryoku.com/next-generation-post-processing-in-call-of-duty-advanced-warfare/) & [LearnOpenGL — Physically Based Bloom](https://learnopengl.com/Guest-Articles/2022/Phys.-Based-Bloom).
  - **Shader Code (AgX):** [Benjamin Wrensch — Minimal AgX Implementation (GLSL/HLSL)](https://iolite-engine.com/blog_posts/minimal_agx_implementation).

---

### 10. Global Suballocated Geometry Arena + Dedicated Async Compute Queue

- **Where it hooks in:** Upgrades [`GpuScene`](../src/gpu_scene.h#L48-L53) buffer ownership and multi-queue submission in [`VulkanEngine::submitAndPresent`](../src/vk_engine.cpp#L521-L585).
- **What to build:**
  1. **Global Geometry Arena:** Today, each imported scene allocates its own `VkBuffer` pair, splitting `GpuDrawRun` batches whenever `indexBuffer` changes. Suballocate all vertices and indices out of one offset-allocated arena (using `VmaVirtualBlock` from VMA's virtual allocator!) so the *entire* opaque scene collapses to **a single `vkCmdDrawIndexedIndirectCount` call per pipeline**.
  2. **Dedicated Async Compute Queue:** Request a separate `VK_QUEUE_COMPUTE_BIT` queue family on GPUs that expose one (e.g., AMD Radeon / NVIDIA). Overlap compute-heavy passes (Hi-Z generation, light clustering, or luminance histogram) with raster passes (shadow cascades or early depth) using your existing `VK_SEMAPHORE_TYPE_TIMELINE` and explicit queue-family ownership transfers (`srcQueueFamilyIndex` / `dstQueueFamilyIndex`), and visualize both queues in `GpuProfiler`.
- **Why it impresses & what you learn:** Suballocation via `VmaVirtualBlock` plus multi-queue timeline synchronization verified clean under Vulkan Synchronization Validation demonstrates rock-solid low-level Vulkan mastery.
- **Examples & References:**
  - **Docs (Suballocation):** [Vulkan Memory Allocator — Virtual Allocator (`VmaVirtualBlock`)](https://gpuopen-librariesandsdks.github.io/VulkanMemoryAllocator/html/virtual_allocator.html).
  - **Docs & Code (Async Compute):** [Vulkan Docs — Asynchronous Compute & Timeline Semaphores](https://docs.vulkan.org/tutorial/latest/Advanced_Vulkan_Compute/08_Asynchronous_Compute/03_timeline_semaphores.html) and [KhronosGroup/Vulkan-Samples — `timeline_semaphore`](https://github.com/KhronosGroup/Vulkan-Samples/tree/main/samples/extensions/timeline_semaphore).

---

## Suggested Implementation Roadmap

You do not need to build all 10 at once—each track compounds on the previous one:

```mermaid
flowchart TD
    Fix["Pre-Flight: Fix Background LOAD_OP, Alpha Blend & glTF PBR Flags"] --> Track1

    subgraph Track1["Phase 1: Studio-Grade Visuals"]
        IBL["#2 Split-Sum IBL + Skybox"] --> Post["#9 Histogram Auto-Exposure + Bloom + AgX"]
        Post --> Shadows["#3 Stabilized CSM + Ray-Query Shadows/AO"]
    end

    Track1 --> Track2

    subgraph Track2["Phase 2: Architecture & Temporal Stability"]
        RG["#4 Render Graph + Auto Barriers"] --> TAA["#7 TAA & Temporal Upscaling"]
        TAA --> Clustered["#8 Clustered Forward (1,000+ Lights)"]
    end

    Track2 --> Track3

    subgraph Track3["Phase 3: Hardcore GPU-Driven Pipeline"]
        Arena["#10 Global Geometry Arena + Async Compute"] --> HiZ["#1 Two-Phase Hi-Z Occlusion Culling"]
        HiZ --> Meshlets["#6 Meshlets + Task/Mesh Shaders + LOD"]
        Meshlets --> VisBuf["#5 Visibility Buffer Compute Resolve"]
    end
```

### Verification Checklist for Every Feature
- **Zero Validation Regressions:** Run Debug builds with Best Practices + Synchronization Validation enabled (`scripts/renderer-smoke.ps1 -Profile Debug`).
- **Measured Numbers:** Record `RelWithDebInfo` CPU record time, GPU pass timestamps (`GpuProfiler`), API draw count, and visible triangle count on `Bistro_v5_2` before and after.
- **RenderDoc Inspection:** Capture a frame in RenderDoc to verify tight `VkDependencyInfo` stages/access masks, mip chains, and resource formats.
