# eden-maleoon: maintenance guide

This fork runs Eden on the Huawei MatePad Mini (MLR-W09): Maleoon 910 GPU, Vulkan 1.2.275,
driver 10.567.2129, HarmonyOS 4.3 running Android 12 apps. This file records what the fork
changes compared with upstream Eden, why, and where the code is, so the changes can be kept
working when upstream is merged in again.

All line numbers refer to the `maleoon` branch as of 14 December 2026.

## Why there is no decompilation

`libyuzu-android.so` is built by CI from the sources in this repository. Decompiling it would
only recover a lossy copy of code that is already here in readable form, so this guide works
from the source and the git history instead.

## 1. Upstream base and diff

The fork's first commit (`f98aaaf`) imports the whole tree in one go. Comparing that tree with
upstream history shows it is upstream Eden at

    a62f75a  2026-11-23  [common] fixes for a few dead links in the codebase (#4765)

plus six changed files (the Android CI workflow and early Huawei changes in
`vk_buffer_cache.cpp`, `vk_pipeline_cache.cpp`, `vk_query_cache.cpp` and `vulkan_device.*`).

Against that base the fork changes 71 files, adding about 2,600 lines and removing about 100.
To see the full diff yourself:

```sh
git clone --filter=blob:none https://git.eden-emu.dev/eden-emu/eden.git upstream
cd upstream
git fetch https://github.com/Vishen-dart-coder/eden-maleoon maleoon:fork
git diff a62f75a fork --stat
```

To update to newer upstream code, merge or rebase the fork's commits onto the new upstream
commit. The areas most likely to conflict are `vk_graphics_pipeline.cpp`,
`vk_pipeline_cache.cpp`, `vk_rasterizer.cpp` and `vulkan_device.cpp`.

## 2. How Huawei is detected

| Check | Where | Notes |
|---|---|---|
| `Device::IsHuawei()` | `vulkan_device.h:326` | `vendorID == 0x19E5`. The driver reports ARM's driver ID, so the driver ID can't be used. |
| `GetDriverName()` returns "Maleoon" | `vulkan_device.cpp:983` | Shown in the overlay and logs instead of "ARM". |
| `IsTiler()` returns true | `vulkan_device.h:331` | Treated as a tile-based GPU. |
| GPU vendor `Huawei` from driver name "Maleoon" | `core/game_settings.cpp` | For per-vendor game settings. |

Almost every workaround is gated on `IsHuawei()`, so other GPUs keep upstream behaviour.

## 3. GPU capabilities on the Maleoon 910

From the device log (`GetSuitability` lines):

| Missing | Effect in Eden |
|---|---|
| `dualSrcBlend` | Blend factors using a second colour are drawn in two passes (section 5.6). |
| `logicOp` | Logic op isn't passed to the driver (`SupportsLogicOp()`, `vulkan_device.h`). |
| `shaderDemoteToHelperInvocation` | Discard uses `OpKill`. |
| `multiViewport`, `maxViewports = 1` | Only one viewport. |
| `vertexPipelineStoresAndAtomics` | Vertex-stage storage writes unavailable. |
| `VK_EXT_vertex_attribute_divisor` | Divisors aren't passed to the driver (`IsExtVertexAttributeDivisorSupported()`). |
| `VK_EXT_extended_dynamic_state` 1/2/3, `VK_EXT_vertex_input_dynamic_state` | Pipeline state is static. EDS3 and VIDS are also removed explicitly (`vulkan_device.cpp:1306`). |
| Several SNORM formats as render targets | Emulated (section 5.4). |
| `maxVertexInputAttributes`/`Bindings` = 16 | Inputs clamped to the device limits. |

Extensions turned off on purpose (`vulkan_device.cpp:1306`): push descriptors and descriptor
buffers, which are broken on many mobile drivers.

## 4. Changes needed to run at all

These are the changes that keep the driver from crashing or the app from being killed. Without
them, games crash or freeze on this tablet.

### 4.1 Recovering from driver crashes during pipeline compilation

Huawei's shader compiler (Bisheng) crashes on some shaders instead of returning an error.

- `common/crash_guard.{h,cpp}`: `Enter`/`Leave` mark a guarded region per thread.
  `TryRecover()` (line 19), called from the SIGSEGV/SIGBUS handler, `siglongjmp`s back into the
  guarded region.
- `dynarmic/backend/exception_handler_posix.cpp`: calls `TryRecover()` and logs the faulting
  module and offset.
- `android/jni/native.cpp`: the SIGABRT handler also unwinds out of a guarded call, since the
  compiler aborts rather than faulting.
- `vulkan_wrapper.cpp:826` `GuardedCompile()`: wraps `vkCreateGraphicsPipelines`. A crash
  becomes a failed pipeline whose draws are skipped.
- `vulkan_wrapper.cpp:878` `SetLargeCompileStack()`: compiles on a thread with a large stack,
  because the compiler recurses deeply. Turned on for Huawei in `vulkan_device.cpp:525`.

### 4.2 Limiting concurrent compiles

`vulkan_wrapper.cpp:775-814`: at most 3 driver compiles run at once (`MAX_PARALLEL_COMPILES`).
A compile counts as slow after 1.5 s (`SLOW_COMPILE_NS`), and a new slot opens when every busy
slot is slow, so one stuck pipeline doesn't block the rest.

### 4.3 Conservative shader profile

`vk_pipeline_cache.cpp:576-640`, Huawei block in the `PipelineCache` constructor:

- SPIR-V capped at version 1.3.
- No int8/int16/int64, 8/16-bit storage, int64 atomics, float controls, fp16 or fp64.
- No subgroup operations, quad control, vote or shuffles.
- No non-uniform descriptor indexing and no typeless image loads.
- `has_broken_phi`: every `OpPhi` becomes a function variable
  (`shader_recompiler/backend/spirv/demote_phis.h:19`), the shape glslang emits. The compiler
  hung on phi-heavy shaders.
- `has_broken_spirv_position_input`: geometry shaders read `gl_Position` through a
  `gl_PerVertex` block.
- `has_broken_descriptor_aliasing` (`vulkan_device.cpp:525`): constant buffers are plain std140
  `vec4` arrays. The compiler was very slow on aliased scalar views.

### 4.4 Geometry shaders

- `vk_graphics_pipeline.cpp:1461`, namespace `HuaweiGeometry`: geometry pipelines are tried once
  per game. If the driver crashes or hangs on one, they are skipped for that game from then on.
- `shader_recompiler/ir_opt/layer_pass.cpp:47` (`drop_layer_writes`): `gl_Layer` writes from
  vertex shaders go to layer 0 instead of through an emulated geometry shader.

### 4.5 Pipeline loading and memory

- `vk_pipeline_cache.cpp:783-1011`, namespaces `HuaweiSlowPipelines` and `HuaweiUsedPipelines`:
  - Only pipelines drawn in recent sessions are preloaded at boot (at most 1,100), and preload
    stops when available memory is low.
  - Pipelines known to take seconds to compile are not preloaded.
  - A pipeline still compiling gets a short wait budget, then its draws are skipped until it is
    ready.
- `vk_graphics_pipeline.cpp:1578`: SPIR-V modules are released once the pipeline is built.
- `vulkan_device.cpp:1694`: the GPU memory budget is capped at 1.5 GiB. GPU memory is ordinary
  RAM on this tablet, and larger budgets got the app killed.
- `texture_cache.h`, `buffer_cache.h`: devices with 2 GiB or less free unused textures and
  buffers earlier, but nothing below 384 MiB.
- `common/host_memory.cpp:597-619`:
  - HarmonyOS refuses to replace a placeholder mapping with `MAP_FIXED` (EINVAL), so the
    placeholder is unmapped first.
  - Large zero fills punch holes instead of using `memset`.

### 4.6 Descriptors and buffers

- `vk_buffer_cache.cpp:366`: every storage buffer is bound, with no cap at the dynamic-buffer
  limit. Unbound descriptors made compute shaders read stale data and took the GPU down.
- `maxwell_to_vk.cpp:321`: images are created only with usages their format supports. The
  driver rejects others, leaving textures missing.
- `vk_texture_cache.cpp:250`: no `VkImageFormatListCreateInfo` on Huawei. A Maleoon port saw
  such images render as garbage tiles.
- `vulkan_device.cpp:525`: scaled vertex formats are converted in the shader.

## 5. Changes for correct rendering

### 5.1 Strict float math (fixes Super Mario Odyssey overexposure)

- **What the code does:** in shaders, `profile.skip_no_contraction_stages = 1`
  (`vk_pipeline_cache.cpp`, Huawei block) keeps `NoContraction` in vertex stages and leaves it
  out of fragment shaders. Implemented in `emit_spirv_floating_point.cpp` (`Decorate`).
- **Why:** without `NoContraction` the driver fuses multiply-adds. The changed rounding blew out
  lighting: white sunlit ground, an orange haze, and brightening while the camera is still.
- **How it was confirmed:** on the device with test mode 3 (strict math everywhere), then test
  mode 8 (vertex stages only), which kept the picture right and ran faster. Fragment shaders
  keep fused multiply-adds for speed.
- **History:** this reverses `d54e554`, which removed `NoContraction` because it was thought to
  crash the compiler. If a game's shaders fail to compile now, test mode 7 restores the old
  behaviour.
- **Related:** when vertex stages lack `NoContraction`, the vertex position is marked
  `Invariant` (`spirv_emit_context.cpp`, `DefineOutputs`).

### 5.2 Min, max and clamp

`need_nan_aware_min_max`: `FMin`/`FMax`/`FClamp` become `NMin`/`NMax`. The driver passes NaN
through `FMin`/`FMax`, which smeared motion-blurred frames.

### 5.3 Cube depth compares

`has_broken_cube_dref_coords` (`emit_spirv_image.cpp`): non-array cube shadow lookups use the
array form, because the driver read the vec3 coordinate as all ones.

### 5.4 Render target formats

| Guest format | Host image | Code |
|---|---|---|
| R8/R8G8/A8B8G8R8 SNORM | SINT image. The shader writes `round(clamp(v,-1,1)*127)`, and the image is sampled through an SNORM view. | `maxwell_to_vk.cpp:384` `EmulatedSnormTargetFormat`, `emit_spirv_context_get_set.cpp` `EmitSetFragColor`, `vk_texture_cache.cpp` (mutable views, blits) |
| R16/R16G16/R16G16B16A16 SNORM | SFLOAT image. Writes are clamped to [-1, 1] and NaN becomes 0. | `maxwell_to_vk.cpp:416` `IsSnormFloatTarget` |
| R16*/RGBA16 FLOAT, B10G11R11 | Writes are clamped to ±65504 (0..65024 for B10G11R11) and NaN becomes 0, so bloom and temporal passes don't spread NaN or infinity. | `vk_pipeline_cache.cpp:303` (`half_float_color_outputs`, `unsigned_float_color_outputs`) |

Clears of these targets are converted the same way (`vk_rasterizer.cpp`, `Clear`).
`maxwell_to_vk.cpp:333` logs each fallback once.

### 5.5 Clears

`vk_rasterizer.cpp:675` (`huawei_clear`): Maleoon drivers were reported to apply only the first
`vkCmdClearAttachments` of a render pass, so each clear gets its own pass.

### 5.6 Dual-source blending without `dualSrcBlend`

`vk_graphics_pipeline.cpp`, `UsesDualSourceEmulation` and `MakePipeline`.
`vk_rasterizer.cpp`, `RecordDraw`.

- The first pass outputs the second colour and scales the target by it.
- The second pass adds the first colour with factor ONE.

The fragment shader is compiled twice (`runtime_info.dual_source_emulation` 1 and 2). This
doesn't run for Super Mario Odyssey, but it does run for any game that blends with a second
colour.

### 5.7 Alpha to coverage at one sample

`vk_pipeline_cache.cpp:293`: the driver ignores alpha-to-coverage at 1 sample, so fully
transparent fragments are discarded instead.

### 5.8 Render pass cost at high resolution

Speed only; the picture should not change. Test mode 13 turns the first two off.

- **Clears** (`vk_rasterizer.cpp`, `Clear`): clearing a new target while another target's pass is
  open ends that pass first, so the clear becomes the next pass's load operation. Before, the
  target's old contents were loaded into tile memory and then overwritten.
- **Barriers** (`vk_scheduler.cpp`, `EndRenderPass`): fragment and compute work waits for the pass
  that ended, vertex work doesn't. When a vertex stage reads an image the GPU wrote,
  `RequireVertexBarriers` goes back to full barriers for the rest of the session and logs it.
- **Early submits** (`FlushWork`, `Clear`): finished passes go to the GPU every 32 draws. Test mode
  12 turns this off.
- A clear is only turned into a load operation when it covers every layer of the target, because
  a load operation clears them all.

## 6. Android changes

- **Legacy flavor:** CI builds the `Legacy` flavor (`.github/workflows/android.yml`), which
  installs on HarmonyOS 4.
- **Default settings** (`common/settings.h`, Android only):
  - 1x resolution (720p handheld, 1080p docked).
  - Bilinear scaling.
  - Async shaders on.
  - The disk shader cache is always loaded and saved.
- **Window size:** the window buffer is sized to the picture on Huawei (`applyHuaweiSurfaceSize`,
  `EmulationFragment.kt:2059`), and touches are scaled to match (`NativeInput.kt`).
- **Loading box:** the game loading box is hidden (`fragment_emulation.xml`).
- **Home Menu:**
  - The games list has a Home Menu entry (`GamesFragment.kt`, `GameAdapter.kt`).
  - Every listed game is registered before the menu boots.
  - `ListApplicationIcon` reads u64 application IDs
    (`ns/read_only_application_control_data_interface.cpp`).
  - `IApplicationManagerInterface` cmd 935 is stubbed.
- **Firmware install** (`FileUtil.kt`, `InstallableActions.kt`):
  - Falls back to `ZipFile` for archives the streaming reader rejects.
  - Accepts NCAs inside one folder.
  - Shows the real error.
- **Rumble:** goes to the controller only (`InputHandler.kt`).
- **Save data:** unknown `SaveDataType` values are logged instead of asserting
  (`savedata_factory.cpp`).

## 7. Diagnostics

| What | Where |
|---|---|
| **Maleoon test mode** (per game, Graphics, Hacks) | `settings.h` `maleoon_test_mode`. Modes: 1 clear in render pass, 2 standard min/max, 3 strict math in all shaders, 4 keep phis, 5 no output clamps, 6 standard clears, 7 no strict math (old), 8 strict math in vertex stages (the default), 9 strict math in fragment shaders, 10 skip shaders still compiling, 11 no non-uniform indexing in the Home Menu, 12 no early GPU submits, 13 old render pass handling (section 5.8), 14 non-uniform indexing in games (slow). |
| Frame stats (draws, clears, dispatches per frame) | `vk_frame_stats.h` |
| Slow pipelines (>= 500 ms logged, >= 3 s remembered) | `vk_graphics_pipeline.cpp:1557`, `huawei_slow_pipelines.txt` in the shader cache folder |
| Recently used pipelines (preload list) | `huawei_used_pipelines.txt` |
| SPIR-V dumps before compiling | Create a file named `dump_spirv` in the log folder (`vk_shader_util.cpp:54`). |
| Crash module and offset, fatal signals, uncaught exceptions | `exception_handler_posix.cpp`, `android/jni/native.cpp` |
| Per-thread CPU use, page faults, memory map | `android/jni/native.cpp` |
| Render target formats per game and whether they're renderable | `vk_render_pass_cache.cpp:163` |
| The log is flushed on every line | `common/logging.cpp` |

## 8. When adding a Huawei workaround

1. Gate it on `device.IsHuawei()`, or on a capability check, so other GPUs keep upstream
   behaviour.
2. If it could be wrong, add a test mode in `vk_pipeline_cache.cpp` (or wherever it applies),
   then add a string and array entry in `res/values/strings.xml` and `arrays.xml`. Testers can
   then confirm it on the device without a new build.
3. Log it once (see `maxwell_to_vk.cpp:329` for the pattern), never per draw. A log line per
   draw or per format lookup has produced over 100,000 lines per session before.
