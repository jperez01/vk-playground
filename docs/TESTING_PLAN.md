# Testing plan

How to test this renderer, what exists today, and what to build next.

## Status

| Step | What | Needs a GPU | Status |
|---|---|---|---|
| 1 | Unit tests for CPU code | No | Done |
| 2 | Move lifetime rules out of Vulkan code and test them | No | Next |
| 3 | Run the renderer without a window, fail on validation errors | Yes, or a CPU driver | Planned |
| 4 | Compare rendered images with approved ones | Same as step 3 | Planned, after 3 |

Update this table when a step changes.

## The idea

Vulkan code mixes two questions. Test them in different ways.

1. **Did we decide correctly?** When a buffer may be freed, how a mip chain is laid out, which node the mouse hit. These are plain values in, plain values out. Keep them apart from Vulkan calls and unit test them.
2. **Did we use Vulkan correctly?** Barriers, layouts, object lifetimes. Only real Vulkan can answer this. Run the renderer with validation on and fail on any error.

A third question, **does it look right?**, needs image comparison. Validation passes on a black screen.

## Where a test goes

| You changed | Test it with |
|---|---|
| Math, parsing, sorting, import, input handling | A unit test in `tests/` |
| When something is freed or reused | Move the rule into a class without Vulkan calls, then a unit test |
| Barriers, layouts, descriptors, resize, shutdown | Step 3. Until then, a Debug run with validation |
| Shaders, or anything about how a frame looks | Step 4. Until then, look at it |

## Run the tests

From an MSVC developer shell:

```sh
cmake --build cmake-build-debug --target unit_tests rendering_exercises
ctest --test-dir cmake-build-debug --output-on-failure
```

Run some of them, or list them all:

```sh
cmake-build-debug/tests/unit_tests.exe --test-case="dds:*"
cmake-build-debug/tests/unit_tests.exe --list-test-cases
```

CI runs both programs in the Windows build job, which must pass before a merge.

## Add a test

1. Put it in the `tests/<area>_test.cpp` file for that area. List new files in `tests/CMakeLists.txt`.
2. If the code under test is not in `scene_cpu`, `rendering_math` or `vkguide_shared`, move it into `scene_cpu` (`src/CMakeLists.txt`). `demo` links the same library, so there is one copy of the code.
3. Start the name with the area and state the behavior: `"camera: diagonal movement is not faster"`.

Rules:

- **Test what a caller sees,** not private details. A refactor that keeps behavior should not break a test.
- **Check that the test can fail.** Break the code on purpose, see the test fail, then undo it.
- **Fixing a bug? Write the test first,** and see it fail.
- **Build small inputs in the test.** No files from `assets/`, which is not in Git. Use `TempDir` when the code needs a real file.
- **No window, GPU or Vulkan driver in `unit_tests`.** CI has none. Vulkan types and enums are fine; Vulkan calls are not.

## Step 1: unit tests for CPU code (done)

| Area | Covered |
|---|---|
| Model import | Node tree, shared index buffer, line meshes, point lights, glTF materials, samplers, texture reuse, emissive lights |
| DDS | Mip layout, DX10 header, rejected files, average color |
| Picking | Mouse to ray, ray against box, a node's box |
| Camera | Movement, opposite keys, pitch limit, view matrix |
| Culling math | In `exercises/rendering_exercises.cpp` |

Not covered yet:

- FBX: units, axes, helper nodes, cone angles
- OBJ materials, embedded textures, spot and directional lights
- `CpuDrawList` and `pickNode`, which need a `GpuScene` filled in without a GPU

### Known bug

`parseDds` accepts some corrupt files:

- A width or height near 2^32 overflows the size math, so the file passes the size check with an empty mip.
- A mip count above what the image size allows passes when the file is long enough. For example, 4x4 with 20 levels.

Both then reach image creation with values Vulkan does not allow. Fix: reject sizes above a sane limit and mip counts above `floor(log2(max(width, height))) + 1`, with a test for each.

## Step 2: lifetime rules

The renderer frees or reuses things once the GPU's timeline passes a value. That rule is only arithmetic, but it sits inside Vulkan code. Move it out, one place at a time:

1. **Texture slots.** Take the slot choice out of `VulkanEngine::reserveGlobalTexture` and `releaseGlobalTexture`. The engine keeps the descriptor writes.
2. **`DeletionQueue`.** Split "which entries are ready" from "destroy them".
3. **`AssetStreamer`.** The retire list, and the budget for staging memory.

Sketch for texture slots:

```cpp
class TextureSlotPool {
public:
    explicit TextureSlotPool(int capacity);
    // Nothing when every slot is in use or still visible to the GPU.
    std::optional<int> reserve(uint64_t gpuCompleted);
    void release(int slot, uint64_t retireAt);
};
```

Test at least:

- A released slot is not handed out before its retire value, and is handed out at that value.
- A full pool returns nothing.
- Loading and unloading many times never needs more slots than are in use at once. Slots leaked this way before #51.

**Done when** all three rules have tests and `demo` uses the new classes.

## Step 3: run without a window

`VulkanEngine::init` always creates a window, a surface and a swapchain, so the renderer cannot run in CI. The frame itself is already drawn into the engine's own images. Only `recordBlitPass` copies the result to the swapchain, so that is the place to split.

1. Make the window, surface, swapchain and ImGui optional at startup. Without them, skip acquire, blit and present.
2. Count validation errors. The default debug messenger only prints them. Use a callback that a test can read.
3. Add a `render_tests` program that fails on any validation error. Cover:
   - start, draw a few frames, shut down
   - load a scene, replace it several times, unload it
   - change the render size
   - each culling mode, with bloom and shadows on and off
4. Run it locally on a real GPU.
5. Try it in CI with a CPU Vulkan driver, such as Mesa's lavapipe.

**Check before step 5:** nobody has tested whether a CPU driver supports what the engine asks for. See `VulkanEngine::initVulkan`: Vulkan 1.3, push descriptors, buffer device address, descriptor indexing, indirect draw count. Swapchain maintenance is needed only with a window.

Validation only sees code that runs, so a path no test takes stays unchecked. Resize, minimize and present still need a window: `scripts/renderer-smoke.ps1` covers part of that on a local machine.

**Done when** `render_tests` passes locally, and either runs in CI or this doc says why it cannot.

## Step 4: compare images

1. Render two or three small scenes at a fixed size and camera, and save the result.
2. Compare with an approved image in the repository. Allow a small difference per pixel, and a small number of pixels over it.
3. On failure, upload the approved image, the new image and the difference.
4. Update an approved image only by hand, in the pull request that changes the look.

Drivers and GPUs give slightly different pixels, so approve images from the one driver CI uses. Good first scenes: a lit box with a shadow, glTF alpha modes side by side, and a bright emitter with bloom.

## Decisions

- **doctest** for unit tests: one header, quick to compile, and Godot uses it for its engine tests. It is vendored in `third_party/doctest`, like ImGui and stb, so it adds nothing to the vcpkg build or the demo package.
- **No fake Vulkan backend.** wgpu has one because it wraps several graphics APIs. Here it would be a lot of code that mostly tests itself.
- **`exercises/` stays separate.** Those are learning exercises. CI runs them too.

## How other projects do it

- [Godot: unit testing](https://docs.godotengine.org/en/stable/engine_details/architecture/unit_testing.html): doctest, built into the engine
- [wgpu: testing](https://github.com/gfx-rs/wgpu/blob/trunk/docs/testing.md): unit, no-GPU, real GPU with validation, and image tests
- [Unreal: screenshot comparison](https://dev.epicgames.com/documentation/en-us/unreal-engine/screenshot-comparison-tool-in-unreal-engine): approved images, with tolerances
- [Filament: rendering tests on lavapipe](https://github.com/google/filament/pull/10560): a CPU Vulkan driver in CI
