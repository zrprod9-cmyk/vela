# Vela MetalFX Vulkan layer

`VK_LAYER_VELA_mtlfx` is an implicit Vulkan layer for aarch64 Linux (armadaOS) that gives **macOS games** run through
[Machlator](https://github.com/K1rAQu/Machlator) (armadaOS's "Machlator (macOS arm64)" Steam compatibility tool) **AMD
FSR 4 in place of their MetalFX temporal upscaler**, on the Hexagon NPU with `VK_LAYER_VELA_npu` (GPU otherwise).
Machlator and the game folder are not changed.

## How it works

Machlator answers a game's `MTLFXTemporalScaler` with AMD FSR 3.1, recorded as eight compute passes of its own
(`runtime/graphics/metal/metal_runtime_mtlfx.inl`, namespace `mtlfx::fsr3`; options in `tools/build_fsr3_shaders.py`:
linear HDR colour, inverted depth, render-size motion vectors that are not jittered). The layer:

1. **Finds the passes.** Machlator strips the SPIR-V debug names, so the layer goes by shape: one `vkCreateComputePipelines`
   call whose first 8 pipelines are passes 0..7 (8 different modules and layouts), followed by variants: one that reuses
   pass 0's module with specialization constant 0 = `VK_TRUE` (prepare inputs for standard, not inverted, depth: always
   there), and with Machlator 0.5 also prepare reactivity with constant 1 = `VK_TRUE` (the game's reactive mask) and an
   accumulate pass on a module of its own (the history through the device's cubic filter, `VK_EXT_filter_cubic`).
   Machlator 0.4 makes 9 pipelines, 0.5 makes 10 or 11.
2. **Follows their descriptor sets** (`vkAllocateDescriptorSets` with those set layouts, `vkUpdateDescriptorSets`): pass 0's
   set holds the game's colour, depth and motion vectors (told apart by format) and the `cbFSR3Upscaler` uniform block, which
   Machlator writes through a mapped, host-coherent buffer before it records the passes (render / output size, jitter,
   motion vector scale, frame index, delta time). Pass 7 (RCAS) holds the output.
3. **Replaces them.** At record time the dispatches of passes 0..6 are held back; at pass 7 the layer records FSR 4 into
   the output instead:
   - inputs FSR 4 does not take as they are are converted by a small compute pass (`vela_mtlfx_convert.comp`): colour in
     another format (Control's RGB10A2) to RGBA16F, standard depth to `1 - d` in R32F (as Machlator's FSR 3.1 flips it),
     an input larger than the render size to its top-left render-size corner;
   - an output texture in a format FSR 4 does not write gets FSR 4's RGBA16F result copied into it.
   When FSR 4 cannot run (no provider, a format or size it does not take, a refused dispatch), the held passes are
   recorded as they were: the frame is Machlator's FSR 3.1 and nothing breaks.
4. **Enables FSR 4's device requirements** (fsr4vk `provider/vulkan_device_features.hpp`) in the game's own
   `VkDeviceCreateInfo`: the feature structures it already chains get the bits (restored after the call), the missing ones
   (mutable descriptor type, descriptor buffer, compute shader derivatives) are put in front, and the three extensions are
   added. The provider's own negotiation (`ffxQuery` `VK_PREPARE_DEVICE`) is not used: it refuses chain structures it does
   not know, and Machlator chains many (ray tracing, graphics pipeline library ...).

The provider is Vela's FSR 4 provider (`provider/`, the sources of the Windows DLL) built for aarch64 Linux
(`provider/build/linux_build_prv.sh`), loaded the first time the game's MetalFX runs. It is given the **application's**
`VkPhysicalDevice` (found through the loader by device UUID: the loader's own entry points the provider calls take no
other) and the loader's `vkGetDeviceProcAddr`, so its commands go through every layer from the top: `VK_LAYER_VELA_npu`
sees them whatever the layer order is (the "VELANPU1" description is chained with `VELA_NPU=1`, mode 2, as Vela's
OptiScaler bridge does). While it runs, this layer's hooks only forward.

Command buffers that another layer allocated below the loader (Vela's `VK_LAYER_VELA_npufg` records its frame generation
in its own) carry no loader dispatch pointer; the layer then uses the game's device, so NPU frame generation works on top.

## Environment

| variable | |
|---|---|
| `VELA_MTLFX=1` | enables the layer (manifest `enable_environment`); `DISABLE_VELA_MTLFX=1` disables it |
| `VELA_MTLFX_PROVIDER` | the provider `.so` (default: `amd_fidelityfx_upscaler_vk.so` beside the layer) |
| `VELA_MTLFX_LOG` | log file (default: stderr) |
| `VELA_MTLFX_OFF_FILE` | while this file exists, FSR 3.1 runs (the panel's Off while the game runs) |
| `FSR4_VK_ASSET_ROOT` | read by the provider: the folder with `fsr411/` |
| `VELA_NPU=1` | also enables `VK_LAYER_VELA_npu`: the FSR 4 network on the NPU |
| `VELA_FAST=1` | FSR 4 Fast (read by the provider) |

The plugin sets all of them through `vela-launch` (`plugin/py_modules/metalfx.py`, `metalfx_env` in `vela_launch.py`):
nothing is written into Steam's launch options.

## Files

| file | what it is |
|---|---|
| `vela_mtlfx_layer.cpp` | the layer (`VML_BUILD`) |
| `vela_mtlfx_convert.comp`, `vela_mtlfx_convert_spv.h` | the conversion pass and its SPIR-V (`glslangValidator -V --target-env vulkan1.1`) |
| `vela_mtlfx.map` | linker version script: exports only the two entry points |
| `VkLayer_VELA_mtlfx.json` | the layer manifest (the plugin writes its own, with the absolute path) |
| `build.sh` | the build |

## Build

Same toolchain as the NPU layer (Ubuntu 24.04, aarch64 GNU cross compiler g++ 13.3, Vulkan headers 1.3.275); the FFX API
headers come from `../provider/fsr4vk/amd-fidelityfx-sdk` (AMD, MIT). From the repository root:

```sh
docker build -t vela-npu-build npu/src
docker run --rm -v "$PWD":/r -e OUT=/r/plugin/assets/mtlfx vela-npu-build sh /r/mtlfx-layer/build.sh
docker run --rm -v "$PWD":/r -e OUT=/r/plugin/assets/mtlfx vela-npu-build sh /r/provider/build/linux_build_prv.sh
```

The second run needs `git`, `python3` and `xz-utils` in the image and network access (Vulkan-Headers v1.4.367).

## Tested

AYN Odin 3 (SM8750, Adreno 830), armadaOS 20261215, Machlator 0.4.12, Vela 0.28.0 + NPU package 42: *Control Ultimate
Edition* (Steam, macOS build), MetalFX on, 960x540 -> 1920x1080: FSR 4.1.1 on the NPU (HTP about 4.4 ms, no timeouts or
errors over thousands of frames), and with NPU FrameGen 2x on top about 40 -> 80 FPS shown.

Machlator 0.5.44 (armadaOS, December 2026), Vela 0.32.1: *Cyberpunk 2077* (macOS build), MetalFX on, 960x540 ->
1920x1080, all inputs and the output taken as they are (11-pipeline batch).

Licence: GPL-3.0-only (see [`../LICENSING.md`](../LICENSING.md)).
