# Testing plan

How to test this renderer, what exists today, and what to build next.

## Status

| Step | What | Needs a GPU | Status |
|---|---|---|---|
| 1 | Unit tests for CPU code | No | Done |
| 2 | Move lifetime rules out of Vulkan code and test them | No | Done |
| 3 | Run the renderer in a hidden window, fail on validation errors | Yes, or a CPU driver | Done |
| 4 | Compare rendered images with approved ones | Same as step 3 | Started: five pictures |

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
| Barriers, layouts, descriptors, loading, resize, shutdown | `tests/render_test.cpp` |
| Shaders, or anything about how a frame looks | A picture in `tests/render_test.cpp`. See step 4 |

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

The render tests are a separate program, because they need a Vulkan driver:

```sh
cmake --build cmake-build-debug --target render_tests
bin/render_tests.exe
```

CI runs all three programs in the Windows build job, which must pass before a merge. There, `scripts/run-tests-in-parallel.ps1` runs each render test in its own process, one per CPU core at a time, and prints the output of failed tests only.

The clang-tidy job also builds the demo in Debug and runs the CPU tests with AddressSanitizer, which stops on reads and writes outside allocated memory and on use after free. To do the same locally, configure a separate Debug build with `-DENABLE_ASAN=ON`.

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
| DDS | Mip layout, DX10 header, size and mip limits, rejected files, average color |
| Picking | Mouse to ray, ray against box, a node's box |
| Camera | Movement, opposite keys, pitch limit, view matrix |
| Culling math | In `exercises/rendering_exercises.cpp` |

Not covered yet:

- FBX: units, axes, helper nodes, cone angles
- OBJ materials, embedded textures, spot and directional lights
- `CpuDrawList` and `pickNode`, which need a `GpuScene` filled in without a GPU

## Step 2: lifetime rules (done)

The renderer frees or reuses things once the GPU's timeline reaches a value. That rule is only a comparison of numbers. `RetireQueue` (`shared/retire_queue.h`) holds it once, with tests. Use it for anything new that waits for the GPU. Today that is:

- **Texture slots.** `TextureSlotPool` chooses the slot. `VulkanEngine` writes the descriptors.
- **`DeletionQueue`.** It adds the locking and the Vulkan destroy calls.
- **`AssetStreamer`.** It keeps staging buffers until the GPU has copied from them. The staging memory budget is not tested: it is one condition tied to thread waiting.

These tests prove the rule, not that callers pass the right value. Step 3 covers part of that.

**Full texture array:** a load checks for all its slots before it reserves any. It waits when released slots will be enough, and otherwise fails with a message. A reload needs slots for the old and the new copy at once, because the old one stays until the new one is ready.

## Step 3: run in a hidden window (done)

`render_tests` starts the real engine with `EngineOptions{.validation = true, .showWindow = false}`. Each test draws some frames, shuts down, and fails if `VulkanEngine::validationErrors` is not zero.

| Covered | How |
|---|---|
| Startup, resize, shutdown | Empty scene, and closing during a load |
| Loading and reloading | The old copy and its texture slots are freed, and the whole model is drawn |
| Culling modes, shadows, bloom | Each mode, with both effects on and off |
| Full texture array | A load that must fail, and one that must wait for the GPU |

Validation also tracks what shaders read and write, so it finds a missing barrier after a compute pass. The layer calls this a heuristic: if it reports a hazard that is not real, check that setting in `VulkanEngine::initVulkan` first.

One test makes a deliberate mistake and expects one error. Without it, a missing validation layer would make every test pass.

In CI, `scripts/ci/install-vulkan-driver.ps1` installs lavapipe, Mesa's CPU Vulkan driver. It supports everything the engine asks for.

Validation only sees code that runs. Not covered yet:

- Minimizing and restoring. `scripts/renderer-smoke.ps1` covers it on a local machine.
- Editor panels and gizmos beyond their first state.
- Authored lights: the test model has none.
- Driver differences: CI sees only lavapipe.

## Step 4: compare images

There are three kinds of check. All use the frame after tone mapping, without editor panels, grid or axes.

**The same frame drawn two ways.** Culling must never change the picture, so the test circles a model and compares no culling with CPU and GPU culling, pixel for pixel. This needs no saved picture and works on any GPU. Prefer this kind when there is a second way to get the same result.

**Exact colors.** In a view mode, a model with known material values must give known colors: roughness 0.5 is 128. This also needs no saved picture. Use it to test a new view mode.

**A frame against an approved picture** in `tests/approved/`. At most 0.1% of pixels may differ by more than 5 of 255 in any channel. The approved pictures come from lavapipe in CI. Other drivers filter textures differently, so there a difference only prints a warning.

| Picture | Catches |
|---|---|
| `alpha-blend-modes` | Opaque, blended and cutout materials, and texture loading |
| `view-base-color`, `view-normal`, `view-wireframe`, `view-lighting-only` | View modes with textures, a normal map, and blended and cutout materials |

Next: a box on a floor in sunlight, spheres from smooth to rough, and a bright emitter with bloom.

### Add or change an approved picture

1. Run the test in CI. It fails and uploads the `render-test-pictures` artifact, with the new picture and, if there is an old one, the difference.
2. **Check that the new picture is right,** against a reference if there is one. The test protects whatever you approve, mistakes included.
3. Copy `<name>-actual.png` to `tests/approved/<name>.png`, in the pull request that changes the look.

### Known limits

- Lavapipe loses blended surfaces under GPU culling. It applies the count from the last `vkCmdDrawIndexedIndirectCount` to a later `vkCmdDrawIndexedIndirect` (seen in Mesa 26.2.6). So the blended culling check skips GPU culling there, and the approved picture uses CPU culling.
- The occlusion check catches large mistakes. Hiding slightly too much can go unseen, because the extra parts are often invisible anyway.

## Decisions

- **doctest** for unit tests: one header, quick to compile, and Godot uses it for its engine tests. It is vendored in `third_party/doctest`, like ImGui and stb, so it adds nothing to the vcpkg build or the demo package.
- **A hidden window, not a windowless mode.** The engine barely changes, and the swapchain is tested too. It needs a desktop session, which GitHub's Windows runners have. Go windowless only if that stops being true.
- **`tests/assets/`** holds small models with a clear license, for tests that need a real file. Credit each one in its README.
- **No fake Vulkan backend.** wgpu has one because it wraps several graphics APIs. Here it would be a lot of code that mostly tests itself.
- **`exercises/` stays separate.** Those are learning exercises. CI runs them too.

## How other projects do it

- [Godot: unit testing](https://docs.godotengine.org/en/stable/engine_details/architecture/unit_testing.html): doctest, built into the engine
- [wgpu: testing](https://github.com/gfx-rs/wgpu/blob/trunk/docs/testing.md): unit, no-GPU, real GPU with validation, and image tests
- [Unreal: screenshot comparison](https://dev.epicgames.com/documentation/en-us/unreal-engine/screenshot-comparison-tool-in-unreal-engine): approved images, with tolerances
- [Filament: rendering tests on lavapipe](https://github.com/google/filament/pull/10560): a CPU Vulkan driver in CI
