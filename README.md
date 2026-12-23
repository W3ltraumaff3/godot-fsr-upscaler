# FSR 4 and FSR 3.1 for Godot 4

An unofficial addon that runs AMD's current FSR upscaler in a stock Godot build:
no custom engine, no engine patch. FSR 4 on Radeon cards that can run it, FSR 3.1
offered on others. Windows, Forward+, Vulkan.

![The same moving picture, native and upscaled from 944x531 to 1600x900](docs/comparison.png)

*The included demo, a crop, with the camera moving. Native with 4x MSAA against
three upscalers that render 944x531 for a 1600x900 window. Radeon RX 9070 XT.*

## Please read this first

> **Made with AI.** All of the code (GDScript, C++, shaders, Python) and all of the
> documentation, this page included, were written by an AI: Claude by Anthropic, in
> Claude Code. A human decided what to build, tried it in a game and published it.
> Don't assume that a human has reviewed every line. If your project, your team or
> the store you publish on has rules about AI-made code, they apply to this addon.

> **A hobby project, published as it is.** We made it for our own game and share it
> in case it helps you.
>
> - No issues, change requests, pull requests or feature requests. They are switched
>   off here.
> - No support, and no promise that it works on your computer or with the next Godot.
> - We probably won't work on it again, unless our own game needs it.
> - **Fork it, change it, sell your game with it.** The MIT license allows all of
>   that, and you don't have to ask.

> **Tested on one graphics card only**, a Radeon RX 9070 XT with Windows 11 and Godot
> 4.7.2. Nothing was tested on NVIDIA, on Intel or on older AMD cards. It ships a
> native Windows DLL that also works as a Vulkan layer inside your game, so test it
> well before you give it to players.

Not made, supported or endorsed by AMD or by the Godot project. AMD, Radeon and
FidelityFX are trademarks of Advanced Micro Devices, Inc.

Please don't submit this code to Godot Engine: its
[contribution rules](https://contributing.godotengine.org/en/latest/development/contribution_rules.html)
don't allow substantial AI-generated code.

## Install

**Set your project to Vulkan first.** Godot gives new projects on Windows Direct3D 12,
and there this addon does nothing (Godot's own FSR 2 runs). In the project settings, set
*Rendering > Rendering Device > Driver > Windows* to `vulkan` and restart the editor. The
renderer has to be Forward+.

**The easy way:** download the zip from the
[releases](https://github.com/W3ltraumaff3/godot-fsr-upscaler/releases), unpack it into
your project so that you get `addons/fsr_upscaler/`, and open the project. The zip
contains AMD's two libraries (36 MB).

**From this repository:** the repository doesn't contain AMD's libraries. A small
Python script fetches them from AMD's own repository and checks their SHA-256:

```text
python addons/fsr_upscaler/setup.py
```

Either way there is no plugin to enable. The native part starts with your game, not
in an editor that was already open.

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

Where the addon can't run, Godot's own FSR 2 does the work. Everything else (which
version runs, sharpness, fallbacks, exporting, limits, how it works inside) is in
[addons/fsr_upscaler/README.md](addons/fsr_upscaler/README.md).

## Demo

This repository is a Godot project. Run `setup.py` as above, open the project and
start it. Keys 1 to 5 switch between the addon, Godot's FSR 2 and FSR 1, bilinear and
native.

The demo also tests itself, which helps after an engine update:

```text
godot --path . --import
godot --path . -- --check --shots C:/some/folder
```

## What it did for our game

One scene of our own game, Radeon RX 9070 XT, 3840x2160 output, time of a whole frame
on the graphics card. "Still" and "moving" say how close the picture is to an 8K
render of the same frame (PSNR in dB, higher is closer), with a still and with a
panning camera. Your game will give other numbers.

| 3D resolution | Upscaler | GPU ms | Still | Moving |
| --- | --- | --- | --- | --- |
| 2160p | none (native, MSAA) | 11.4 | 32.1 | 31.2 |
| 1440p | **FSR 4** (addon) | 10.0 | 31.6 | 29.0 |
| 1440p | FSR 3.1 (addon) | 9.1 | 30.2 | 25.5 |
| 1440p | FSR 2.2 (Godot) | 9.0 | 30.7 | 28.2 |
| 1440p | FSR 1 (Godot) | 8.1 | 27.6 | 27.1 |

FSR 3.1 blurred leaves and grass while the camera moved. In our game we only use FSR 4
by default and leave 3.1 as a choice.

## License

[MIT](LICENSE). AMD's libraries and headers and one header from Godot are MIT too; their
notices are in [addons/fsr_upscaler/licenses](addons/fsr_upscaler/licenses). If you ship
a game with this addon, include these notices.
