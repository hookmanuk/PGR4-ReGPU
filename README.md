# Project Gotham Racing 4 VR

**Play Project Gotham Racing 4 in a PC VR headset**, from the driver's seat, in full stereo 3D with head tracking.

This is a modified version of [PGR4:ReGPU](https://github.com/zer0ducksgiven/PGR4-ReGPU). Each release has the number of the PGR4:ReGPU release it is based on: 0.5.5-vr is PGR4:ReGPU 0.5.5 with VR. It is not made or supported by the PGR4:ReGPU team, so please don't report its problems to them.

### What you need

- Windows 10 or 11 (64-bit) and a Direct3D 12 graphics card
- A PC VR headset that works with OpenXR, for example through SteamVR
- A controller or a steering wheel
- Your own Xbox 360 disc image (`.iso`) of Project Gotham Racing 4, the World version (En, Ja, Fr, De, Es, It, Zh, Ko, Pl, Ru, Cs, Hu)
- Title Update #2 for the game (a file named like `TU_16L61VP_...`)
- About 7 GB of free disk space

### Install and play

1. Download `PGR4-VR-Setup-<version>.exe` from the [latest release](../../releases/latest) and run it.
2. Choose your disc image and title update when it asks. It then builds the game files from your disc, which takes a few minutes.
3. Connect the headset and start SteamVR, or your headset's own OpenXR software.
4. Open **Project Gotham Racing 4 VR** from the Start menu and press **Play**. The first start prepares the game's shaders, which takes a few minutes more.

No disc files are included. The installer is not signed, so Windows may warn you the first time: choose **More info > Run anyway**.

It installs beside the original PGR4:ReGPU, not over it. The two share their saves and settings, in `Documents\pgr4`.

### In the headset

- **Back** on the controller or wheel, or **F8** on the keyboard, recentres the view.
- **LB** changes the camera. Every race starts in the cockpit view, which is the one VR is made for.

These are in the launcher:

| Setting | Default | What it does |
|---|---|---|
| **VR resolution** | 100% | Sharpness of the picture. If the game stutters, lower this first |
| **HUD size** | 130% | Size of the map, speed and position in a race. A bigger HUD sits further out, clear of the mirrors |
| **HUD distance** | 50 cm | How far away that display floats |
| **Road bumps** | Off | Lets the view jolt over bumps and in fast corners, as in the original game |
| **Motion blur** | Off | The game's blur at speed |

MSAA, FXAA and the other settings on the **Graphics** tab work in VR too. FXAA smooths jagged edges for little cost, and is off by default. Press **F** in the game to compare it on and off.

### HD textures (optional)

This version can load the HD texture pack made for [PGR4_2026](https://github.com/tazzkiller/PGR4_2026) by tazzkiller. Roads look sharper, and buildings a little crisper. The difference is subtle from the driver's seat.

1. Get `textures_hd.pak` (6.5 GB) from the PGR4_2026 project.
2. Put it in `Documents\pgr4`, or next to `pgr4.exe` (in `build\rel` inside the folder you installed to).
3. Start the game. The textures are on by default once the file is there.

The **HD textures** switch on the launcher's **Graphics** tab shows whether the file was found. In the game, press **T** to switch between the HD and original textures.

The pack uses up to 3 GB more video memory. If the game stutters, turn it off.

The pack is not included here, and this project is not affiliated with PGR4_2026. Please don't report problems with this version to them. Thanks to tazzkiller for the pack and its format.

### Good to know

- Only the cockpit view in cars has been properly tested. The other cameras and motorbikes work, but may have problems.
- At some HUD sizes, the map can cover part of a side mirror in left-hand-drive cars. Raise **HUD size** if it does.
- Camera shake is always off.
- This version doesn't check for updates or send any logs or reports. New versions appear on the [releases page](../../releases).

To play on a monitor instead, switch **VR** off in the launcher.

### Building a release

Build the game as described under [Building](#building). Unpack Python's `python-3.12-embed-amd64.zip` into `out\pyembed\py`, install Inno Setup 6, then run [`installer/build-installer.ps1`](installer/build-installer.ps1) with `-Version`.

**Everything below is PGR4:ReGPU's own README.** Its downloads install the original port, without VR.

---

# PGR4:ReGPU

A native PC port of **Project Gotham Racing 4** (Bizarre Creations, 2007, Xbox 360). It is not an
emulator: nothing interprets the console's code or runs it in a virtual machine.

- **The game code is native x64.** [ReXenon](https://github.com/zer0ducksgiven/ReXenon) (our fork of
  XenonRecomp) translates the game's PowerPC code ahead of time into C++, which is compiled into `pgr4.exe`. The console's
  kernel and system calls are reimplemented as ordinary Windows code.
- **The graphics are native Direct3D 12.** **ReGPU**, the renderer in `thirdparty/ReGPU`, turns the
  game's GPU commands into Direct3D 12 draws, and its shaders (Xenos microcode) into HLSL compiled for
  your GPU. Pipelines are cached, so a shader compiles once.

 No game files are included: you need your own copy of the disc
(and, optionally, Title Update #2 and DLC).

## ReGPU

ReGPU gives the port a PC renderer instead of a GPU emulator. The game draws exactly as it did on the
console, writing command packets and calling the `Vd*` video functions, and ReGPU builds Direct3D 12
work from them:

- **Shaders:** each Xenos shader is translated once to HLSL and compiled to a D3D12 pipeline, cached on
  disk between runs.
- **Render targets:** the console's 10 MB EDRAM tiles and resolves become D3D12 render targets and
  copies, with real MSAA.
- **Textures:** the console's tiled, big-endian formats are converted to D3D12 textures as the game
  uploads them.
- **PC features the console never had:** any resolution, anisotropic
  filtering, an uncapped or custom frame rate.

It started in the Forza Motorsport 2 port and was proven on this one; fixes made for PGR4 go back into
it.

## What's here

| Folder | What it is |
|---|---|
| `src/` | The port's runtime: the console kernel and XAM, memory, threads, file system, audio (XMA, WMA via XMP), saves and profiles, settings, and the game-specific hooks (`src/hooks/`) |
| `thirdparty/ReGPU/` | The renderer: command processor, Xenos shader microcode to HLSL, EDRAM, resolves, MSAA, texture formats, upscaling (FSR 1) and the debug server. Was a submodule of `zer0ducksgiven/ReGPU`; it now lives in this repository |
| `config/pgr4.toml` | ReXenon's function boundaries and jump tables for `default.xex` with Title Update #2 |
| `tools/` | Disc and package extraction (`xiso.py`, `stfs.py`), recompile (`recomp.sh`), import and stub generators |
| `launcher/PGR4Launcher/` | The launcher (C#, Photino): install, graphics settings, DLC and mods, profiles and 360 save import, title update import, photos, updates |
| `installer/` | The Inno Setup installer and first-boot setup |

## Building

Windows 10/11, a Direct3D 12 GPU, clang-cl, CMake 3.25+, Ninja, Python 3, and the .NET SDK for the
launcher.

```sh
py -3 tools/xiso.py extract "<PGR4 disc>.iso" game
py -3 tools/stfs.py update "<TU_16L61VP_...>" out/tu2
sh tools/recomp.sh                 # ReXenon: game/default.xex + TU2 -> out/ppc
cmake --build build/rel            # pgr4.exe
dotnet build launcher/PGR4Launcher -c Release
```

`play.cmd` starts the game from the repository root (logs to `out/play.log`).

## DLC

360 DLC packages install through the launcher's **Add DLC**. The Kellogg's Typhon promo, whose 360
package is lost, installs from its zip of rebuilt files (`PGR4-Kelloggs-Typhon-DLC.zip`) through the
same button.

## Contributors

- **Scott** ([zer0ducksgiven](https://github.com/zer0ducksgiven)): the port and ReGPU.

ReGPU contributors:

- **[Aiden-Piercee](https://github.com/Aiden-Piercee)**: ring buffer replacement without racing the
  command processor, depth-only alpha test and clear fixes for fixed-point targets, pixel-shader kills
  in depth-only passes, regpuctl whole-frame capture and draw counts.
- **[tankyx](https://github.com/tankyx)**: explicit-LOD sampling in vertex shaders; skipping microcode
  that cannot be a shader.
- ReGPU also carries fixes from the Forza Motorsport 2, Forza Motorsport 4 and Glue2GPU ports.

## Credits

- [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (MIT), through our fork
  [ReXenon](https://github.com/zer0ducksgiven/ReXenon).
- [Xenia](https://github.com/xenia-project/xenia)'s research into the Xenos GPU and the Xbox 360
  kernel informed this work. No Xenia code is included.
- AMD FidelityFX SDK (MIT); Microsoft's `d3dcompiler_47.dll` (Windows SDK redistributable);
  [Photino.NET](https://github.com/tryphotino/photino.NET) for the launcher.

Project Gotham Racing 4 is © Microsoft. This project contains none of its code or data.
