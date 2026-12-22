# Handoff: Hi-Z depth pyramid
Written: 2026-12-09 16:02:37 -05:00. Updated: 2026-12-21.

## Goal and next action

Two-phase Hi-Z occlusion culling works with GPU culling on branch `feature/hiz-depth-pyramid`, open as a pull request against `master`.

Stats shows an occluded count, and **View -> Occlusion culling** toggles the test. Next action: merge the branch. Candidate follow-ups: measure GPU time with the test on and off, then shadow culling cost.

## Decisions and constraints (with reasons)

- In reversed Z, each pyramid texel stores the **farthest** covered depth (minimum). Out-of-viewport source reads return `0.0` (far), which is conservative. An eventual object test uses the **nearest** depth of a conservative bound and culls only if every covered texel proves occlusion. Near-plane handling is a later culling problem.
- Geometry depth stays at the real viewport size. Each axis is rounded up to a power of two independently. Pyramid mip 0 is the first half-resolution output (extent `padded / 2`), not a full-resolution copy. Each axis stops shrinking at 1 texel. Mip `m` has extent `paddedExtent >> (m + 1)`.
- **Changed from the original plan: two dispatches, not a single dispatch with a completion counter.** Learner's reason: simpler to understand and fine for a first version. Revisit if profiling shows the second dispatch and barrier matter, or if padded extents above 4096 are needed. The single-pass atomic-counter design (SPD style, `globallycoherent` images, per-frame counter reset) remains the documented alternative.
  - Pass 1 (`baseMip = 0`): one group per 64x64 depth tile, writes mips 0 to 5. Mips 0 and 1 come from registers; mips 2 to 5 use `groupshared` ping-pong.
  - Barrier, then pass 2 (`baseMip = 6`): one group reads mip 5 and writes mips 6 to 11. Runs only if `mipCount > 6`.
- **One push field, `baseMip`**, selects everything: `baseMip == 0` reads `geometryDepth`, otherwise `pyramidMips[baseMip - 1]`. `mipCount` is the total pyramid size. A pass writes mips `baseMip` to `min(mipCount, baseMip + 6) - 1` (`MipsPerPass = 6 = log2(TileSize)`). The learner chose this over a separate source-selector field.
- **`level` in the loop is the absolute mip number.** `currentTileSize` and `destinationTileSize` are relative to the pass (`TileSize >> 2` = 16 at the first loop level). `sourceExtent()` and `mipExtent(mip)` give the source and destination sizes; each axis stops at 1.
- Mip 1 is not stored for sharing from other lanes. A lane's four mip 0 values are its own 2x2 patch, so mip 1 is the `min` of its registers (`mip1Depth`). The publish step writes buffer 0, and `readBuf` swaps after each loop level.
- Shared memory: `sharedMipDepth[2][16][16]` ping-pong (2 KB total). Largest shared level is mip 1 (16x16). One barrier per level; it also stops level N+1 from overwriting a buffer level N may still read.
- Host (assistant-owned): `DepthPyramidPass` (`src/depth_pyramid_pass.{h,cpp}`), one `R32_SFLOAT` pyramid per frame slot with one single-mip view per level, push descriptor with depth as a sampled image and 12 storage views. Unused storage slots reuse the last real mip view (never indexed). Recorded in `VulkanEngine::draw()` between geometry and bloom. Depth image gained `SAMPLED` usage. The geometry pass's depth transition now also waits on compute reads (prior frame's pyramid pass). The device now requires `shaderStorageImageArrayDynamicIndexing`.
- Push constants live in `shaders/gpu_shared.h` as `GPUDepthPyramidPushConstants` (24 bytes, `static_assert`ed, new `GPU_UINT2` macro). The shader includes that header instead of declaring its own struct.
- The pass disables itself and logs to stderr if the padded extent exceeds 4096 on either axis. One pass-2 group covers at most a 64x64 mip 5. Chosen over silently wrong top mips.

## Two-phase culling

- Frame order: early cull and draw (objects visible last frame and in the frustum), depth pyramid, late cull (frustum, then `isBoxUnoccluded`), late draw (newly visible opaque, then guides and transparent).
- `GpuScene` owns the visibility buffer, one uint per object id, zeroed on rebuild, so the first frame draws everything in the late pass.
- `compacted` and `runCounts` hold early entries, then late entries.
- `isBoxUnoccluded` answers "visible" for a box that crosses the near plane. It reads at most 2x2 texels at the first mip whose texel is at least as wide as the screen rectangle.
- `DepthPyramidPass::prepare` moves the slot's pyramid to `GENERAL` before the early cull binds it. `record` returns depth to `DEPTH_ATTACHMENT_OPTIMAL` for the late draw.

## Learner work

The learner wrote the pyramid shader logic (see the history of `76c04f6`) and most of `isBoxUnoccluded`. The assistant wrote the pixel clamp, the rectangle size, the four texel reads, and the two-phase host code and shader flow. In learning mode, give the facts and a worked example with each task, and show a diagram for geometry.

## Current state and evidence

- After the runs below, a cleanup pass changed both shaders, the cull push constants and counters, the mesh-pass helpers, and made the pyramid build only when the occlusion test reads it. Build and `spirv-val` pass. The user then reported that the Debug checks passed: large occluded count with nothing missing, zero count and near-zero pyramid time with occlusion off, and no `ERROR` or `HAZARD` lines after a resize and close. That log was not reviewed by the assistant, and the new pyramid mips have not been compared in a capture.

- RelWithDebInfo build passes on arm64 with Visual Studio's CMake and Ninja.
- Pyramid values: all 12 mips of one 3072x1920 Nsight capture matched a CPU minimum-reduction of the captured depth. The capture predates the two-phase changes.
- The user ran the two-phase demo and reported that it works.
- Debug run by the user with both Bistro files loaded: the log had no validation errors and no synchronization hazards. It had a duplicate-layer warning and best-practices warnings about small dedicated allocations. It followed the fix that added a `SAMPLED_IMAGE` size to the descriptor pool for the cull pyramid binding. The log does not show which interactions were exercised.
- With occlusion on, one Bistro view drew 727 of 3653 surfaces and counted 2411 as occluded.
- Not verified: odd or smaller viewports, performance with the test on and off.
- RenderDoc (x64) cannot capture the arm64 demo. Use Nsight Graphics.
