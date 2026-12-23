# fsr_upscaler: AMD FSR 4 and FSR 3.1 for Godot 4

Runs AMD's current FSR upscaler inside a stock Godot build (Forward+, Vulkan,
Windows x86_64), without a custom engine. Where it cannot run, the viewport
simply keeps the engine's own FSR 2.

**Made with AI.** All of the code and the documentation were written by an AI
(Claude by Anthropic, in Claude Code). A human decided what to build, tried it in
a game and published it. Don't assume that a human has reviewed every line.

**A hobby project, published as it is** at
<https://github.com/W3ltraumaff3/godot-fsr-upscaler>. No issues, change requests,
pull requests or support, and probably no further work unless our own game needs
it. Fork it freely (MIT). Not made or endorsed by AMD or the Godot project.

## Use

```gdscript
var fsr := FsrUpscaler.new()
var compositor := Compositor.new()
compositor.compositor_effects = [fsr]          # last, after your own effects
world_environment.compositor = compositor
fsr.attach(get_viewport())
get_viewport().scaling_3d_mode = Viewport.SCALING_3D_MODE_FSR2
get_viewport().scaling_3d_scale = 0.67          # no MSAA, FXAA or TAA with it
```

- `FsrUpscaler.available()` / `versions()` / `default_name()`: what this
  graphics card and driver can run ("FSR 4", "FSR 3.1"). Empty without the
  native part, on other systems, renderers and in headless runs. The first
  call loads AMD's library; `amd_card()` does not, so ask that first where only
  FSR 4 matters.
- `active`, `sharpness`, `force_version`, `fsr3_tuning`, `cut_distance`,
  `cut_angle`, `reset_history()`.
- `state(viewport)`, `running_version(viewport)`, `failure()`,
  `FsrUpscaler.diagnostics()`, the signal `gave_up`: what really happens.
- `FsrUpscaler.blocked_by_crash()` / `unblock()`: see "Safety".

The best version runs: FSR 4 on AMD cards and drivers that can run its network,
FSR 3.1 on the others. **Tested on one card only, a Radeon RX 9070 XT** (FSR
3.1.6 and 2.3.4 were forced there). Not tested on NVIDIA, on Intel or on older
AMD cards, so offer it there as a choice rather than as the default.

## Set-up

The project needs the renderer Forward+ and `rendering/rendering_device/driver.windows`
set to `vulkan`. Godot gives new projects `d3d12` there, and then the engine's
FSR 2 is all that runs.

The zip from the releases page is complete: unpack it and open the project. A copy
from the repository first needs AMD's libraries:

```text
python addons/fsr_upscaler/setup.py            # fetches AMD's two DLLs (checksummed), writes fsr_upscaler.gdextension
godot --headless --path . --import             # once, so that Godot registers the extension
```

`setup.py --remove` switches the native part off again. `fsr_upscaler.gdextension`
and AMD's DLLs are not meant for version control. An export for Windows copies
the four files of `bin/` next to the executable (they must stay there). Leave
`addons/fsr_upscaler/*.gdextension` and `bin/` out of the presets for other
systems and for servers; the script itself does no harm there.

The native part starts with the program. An editor that was already open when the
addon arrived has to be restarted before it runs there, too.

Rebuild `bin/fsr_upscaler.dll` with `native/build.bat` (Visual Studio 2022 and
the Vulkan headers). The build is repeatable: with the same compiler and headers
(those in Godot 4.7.2's source) it gives the same file, byte for byte. SHA-256 of
the one here:
`4803afcf31f03633d0ba2831e7dd513ab1941a3c4bb371663dca74feb0c83b3f`.

## How it works

Godot offers no custom upscaler and no access to its command buffer, so three
mechanisms are combined:

1. **The slot.** The viewport stays in FSR 2 mode, therefore the engine jitters
   the camera and biases the texture mipmaps. Before a frame is drawn, the
   viewport's render buffers are configured again, unchanged except for the
   scaling mode: "MetalFX temporal", which does not exist on Vulkan. The
   renderer then skips its own upscaling pass but still takes the picture from
   the texture `color_upscaled`, which this CompositorEffect fills.
2. **The command buffer.** The native DLL is also an explicit Vulkan layer. It
   is switched on with the loader's environment variables while the extension
   starts, before Godot creates its instance, and the variables are removed
   again before anything else can inherit them. The layer looks for one compute
   dispatch whose push constant starts with a 16-byte marker and records
   `ffxDispatch` in its place. RenderingDevice's own tracking of the marker
   dispatch gives the barriers and image layouts FSR expects.
3. **Device features.** FSR 4's shaders need features Godot does not enable
   (cooperative matrices, 8-bit floats, integer dot products ...). On AMD cards
   the layer adds those the card supports to `vkCreateDevice`. FSR 3.1 needs one
   extension only, `VK_KHR_compute_shader_derivatives` (linear groups), so that
   is all other cards are asked for. If the driver lacks it or refuses, the
   device is created exactly as Godot asked and the library is not offered.
   `VK_AMD_device_coherent_memory` is left out on purpose, although AMD's sample
   uses it: AMD's back end takes the last matching memory type, which with that
   extension is uncached video memory, and FSR 4 then takes 3.5 ms instead of
   1.7 ms (RX 9070 XT, 4K output).

## Safety

- Every failure ends in the engine's FSR 2: no layer, no DLL, no matching
  feature, a context that cannot be made, a failing dispatch.
- The marker dispatch is itself a plain bicubic upscale, so there is a picture
  even when nothing replaces it.
- A context is made on a worker thread while FSR 2 keeps running. Changing the
  render resolution needs neither a new context nor a new history.
- Calls into AMD's library are guarded against exceptions. A small file
  (`%APPDATA%/Godot/fsr_upscaler/<exe>.state`) marks the start-up phases: when a
  start dies inside one, the next start leaves everything out until
  `unblock()` is called.
- `--headless`, `--no-fsr-layer` or the environment variable
  `FSR_UPSCALER_OFF=1` keep the layer out of a start.

## Limits

- On Linux and macOS Godot reports at every start that this extension has no
  library for the system. Nothing else happens there: FSR 2 runs.
- Windows, Vulkan, Forward+, one view (no XR), perspective cameras with a
  centred projection.
- No "reactive" mask for transparent surfaces: in this scaling mode the engine
  does not say where they are. FSR 4 does not ask for one; FSR 3.1 then guesses
  from the picture.
- Not found in a folder with a semicolon in its path (the Vulkan loader splits
  there) or with a path longer than about 220 characters.

### After an engine update

Written for and tested with **Godot 4.7.2**. It relies on these internals, so
look at them again with every new version, then watch a moving scene with
`state(viewport)` and `failure()` printed:

| What | Where in the engine |
| --- | --- |
| `VIEWPORT_SCALING_3D_MODE_METALFX_TEMPORAL` may be set on Vulkan, and the renderer then skips its own upscaling but keeps the internal resolution | `renderer_scene_render_rd.cpp`, `render_forward_clustered.cpp` (`scale_type`), `render_scene_buffers_rd.cpp` (`configure`) |
| The tonemapper reads the texture `render_buffers/color_upscaled` when it exists and the mode is FSR 2 or MetalFX temporal | `renderer_scene_render_rd.cpp` (`use_upscaled_texture`) |
| Jitter and mipmap bias follow the *viewport's* mode (FSR 2), not that of its buffers | `renderer_viewport.cpp` |
| `needs_motion_vectors` of a CompositorEffect fills the velocity buffer; the sky is left at zero | `render_forward_clustered.cpp` |
| A uniform set of sampled textures and one storage image leaves them in the layouts `SHADER_READ_ONLY_OPTIMAL` and `GENERAL` | `rendering_device_graph.cpp` |
| Vulkan features are requested as `VkPhysicalDeviceVulkan11Features` plus single structs, not as the 1.2/1.3 structs | `rendering_device_driver_vulkan.cpp` (`_initialize_device`) |
| GDExtensions start (`INITIALIZATION_LEVEL_CORE`) before the Vulkan instance is made | `main.cpp` |

## Where things come from

| Part | Origin | License |
| --- | --- | --- |
| `fsr_upscaler.gd`, `setup.py`, `native/fsr_upscaler.cpp`, `native/build.bat` | written by an AI (Claude) for this addon | MIT, `LICENSE` |
| idea of using the unused MetalFX-temporal mode as a slot, and that the sky's velocity must be filled in then | [latency_upscaling addon](https://github.com/M-Rocchinotti/godot-latency-upscaling) by M-Rocchinotti and contributors, commit e0858fd (read as a reference; no code taken over) | MIT |
| `reproject` formula in the prepare shader | Godot Engine, `motion_vector_inc.glsl` | MIT, `licenses/GODOT_LICENSE.txt` |
| `native/ffx/**` (4 headers) | [AMD FSR SDK 2.4.0](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK), unchanged | MIT, `licenses/AMD_FSR_SDK_LICENSE.txt` |
| `native/gdextension_interface.h` | generated from Godot Engine 4.7.2 | MIT, `licenses/GODOT_LICENSE.txt` |
| `bin/amd_fidelityfx_loader_vk.dll` (1.0.2.4555), `bin/amd_fidelityfx_upscaler_vk.dll` (4.1.2.4555) | AMD FSR SDK 2.4.0, `Kits/FidelityFX/signedbin/`, signed by Advanced Micro Devices, Inc.; fetched by `setup.py`, SHA-256 there | MIT, same file |
