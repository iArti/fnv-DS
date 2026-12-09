# fnv-DS: Fallout: New Vegas on Anbernic RG DS

A work-in-progress fork of [fnv-handheld](https://github.com/Darrel-954/fnv-handheld) for **Anbernic RG DS** on
**64-bit ROCKNIX**, using native ARM64 recompilation, SDL2 and OpenGL ES 3.

**Status:** build and launcher preparation. An on-device build and performance are not yet verified.
The first target is one fullscreen game view and the built-in controller (both sticks). A separate interactive
Pip-Boy on the lower display is a future milestone, not supported yet.

Use the ROCKNIX image for the RG DS and the graphics driver it already provides. Do not install a different
device's image or GPU libraries. The game and generated files are not included: build locally from your
own unmodified Steam installation, and do not share the generated game files.

## Installing: three steps

The port is installed like other PortMaster-style ports, except that you build its files yourself from your own copy
of the game. Nothing is downloaded to or installed on the device automatically.

1. **Build on your PC.** Run `./build.sh` (Linux) or `build.bat` (Windows, see [WINDOWS.md](WINDOWS.md)). It asks
   where your Steam copy of Fallout: New Vegas is installed and writes the finished files to `output/`.
2. **Copy to the SD card yourself.** Put `output/Fallout New Vegas.sh` and `output/fnv/` into the `roms/ports` folder
   of the device's games partition.
3. **Play.** Start Fallout New Vegas from the Ports menu.

Why the PC does the work: the game's x86 code has to be recompiled for ARM, which needs a compiler and several GB of
RAM. The recompiled binary is a translation of Bethesda's code, so it cannot be shared: everyone builds their own.

## 1. Build on your PC

### Requirements

- An x86-64 PC with **Linux**, or **Windows 10/11 with WSL** (all Windows steps are in [WINDOWS.md](WINDOWS.md)).
- **16 GB RAM** recommended (8 GB works, slower: the script runs one compile job per ~1.5 GB). ~25 GB free disk.
- Fallout: New Vegas from **Steam**, installed and unmodified (version 1.4.0.525, the only Steam version). The script
  checks the exe's hash before doing anything. All DLC you own are included automatically.
- Linux packages:
  - Arch: `clang lld llvm python git curl unzip xz wine zlib`
  - Debian/Ubuntu: `clang lld llvm python3 python3-venv git curl unzip xz-utils wine zlib1g-dev`
  - Fedora: `clang lld llvm python3 git curl unzip xz wine zlib-devel`
- clang with C++17: tested with clang 18 (Ubuntu 24.04) and clang 23.
- **Wine with Wine Mono**, to run Steamless (a Windows .NET tool). A fresh Wine prefix asks to install Wine Mono the
  first time: accept. On Arch, the `wine-mono` package installs it system-wide.

The script downloads the rest into git-ignored folders: the Arm GNU toolchain 15.2,
[Steamless](https://github.com/atom0s/Steamless) 3.1.0.5, [fnv_decomp](https://github.com/momusdigital/fnv_decomp),
[etcpak](https://github.com/wolfpld/etcpak), Python's `capstone`, and Debian's arm64 SDL2/EGL/GLES packages (for
linking only; the device uses its own). No containers or virtual machines are involved.

### Run the build

```sh
git clone https://github.com/iArti/fnv-DS.git
cd fnv-DS
./build.sh --check
./build.sh
```

`./build.sh --check` checks the host tools without downloading anything. Add a game directory after `--check` to validate the Steam executable and base game files without building.

It looks for the game in your Steam libraries and asks you to confirm, or to type the folder (in Steam: right-click
the game > Manage > Browse local files). You can also pass the folder: `./build.sh "/path/to/Fallout New Vegas"`.

It takes 30-90 minutes. A rerun skips the steps that are already done. The steps:

1. Downloads the tools listed above.
2. Copies `FalloutNV.exe` into `game/` and removes the Steam DRM wrapper from the copy with Steamless. Your Steam
   install is only read, never modified.
3. Recompiles the exe to C++ (`recomp/out/`) and compiles it for the handheld's ARM CPU.
4. Converts every texture to ETC2, a format the handheld's GPU reads natively (`work/textures.etc2pack`, 1.8 GB). It
   also makes smaller copies of the base game's texture and sound archives (`work/mobile/`) to keep the initial build light on memory.
5. Writes `output/`:
   - `output/Fallout New Vegas.sh`: the entry in the Ports menu.
   - `output/fnv/`: the game folder: the binary, your game data, the texture pack and the launcher script (8.5 GB).

Options: a second argument sets another output folder; `FNV_JOBS=4 ./build.sh` limits the compile jobs;
`FNV_SKIP_DATA=1` builds only the binary.

## 2. Copy to the SD card

Copy the two items from `output/` into the **`roms/ports`** folder of the device's games partition, the same place as
other ports:

```
output/Fallout New Vegas.sh   ->  roms/ports/Fallout New Vegas.sh
output/fnv/                   ->  roms/ports/fnv/
```

The folder must be named `fnv`, next to the `.sh` file. The copy is about 9 GB, so check the free space first.

- **Games on a second SD card** (exFAT): put the card in your PC and copy with your file manager. This works on
  Windows, macOS and Linux.
- **Games on the system card** (ROCKNIX's ext4 games partition): Linux can write it directly. Windows cannot: copy
  over Wi-Fi through the device's network share instead, see [WINDOWS.md](WINDOWS.md), "Copying to the SD card from
  Windows".

## 3. Play

Put the card back, restart the device (or update the game lists from EmulationStation's menu) and start
**Fallout New Vegas** from **Ports**. The first start takes about a minute to reach the main menu. New areas are slower
the first time while the shader cache fills.

To update the port later: back up `roms/ports/fnv/docs/` (your settings and saves), replace the two items, then put
`docs/` back.

### Controls and settings

- The game's own controller support is used: prompts, analog movement and rumble. The face buttons follow the labels
  printed on the device.
- **Quit**: from the game's menu, or hold the Menu/guide button for 2 seconds.
- **Settings > Display** has options added by the port:
  - **Image Space**: post-processing; "menus only" by default.
  - **Interior Lighting**: Fast or Full. Fast caps the lights per object and gives +40% in lit interiors.
  - **Draw Distance**: Full, Far, Medium or Near.
  - **FPS Cap**: 20, 30 or 60.
  - **FPS Counter**: on or off.
  - **Resolution**: 640x480, 480x360 (default), 400x300 or 320x240. The game renders at this size and scales it to the
    screen. It takes effect the next time the game starts.
- Settings and the port's options are saved in `fnv/docs/My Games/FalloutNV/` (`Fallout.ini`, `port.ini`). Saves are
  in `Saves/` there.
- A built-in low graphics preset (480x360 internal resolution, short draw distances) is applied unless you change a
  setting in the menu.
- Log files: `fnv/play.log` and `fnv/play.out`.

### First hardware check

- Start with the existing 480×360 internal preset. Check the menu, a save outdoors and an interior, and test
  the two sticks separately for movement and camera. Keep zram enabled for the first run; no kernel or GPU
  memory limits are changed by the launcher.
- `play.out` records the Sway/Wayland socket; `play.log` records the SDL outputs, selected output and gamepad.
  If Sway chooses the wrong panel, use the display index shown in that log. With an SSH shell on the device,
  run `FNV_DISPLAY_INDEX=1 sh /storage/roms/ports/fnv/play.sh` (replace the index/path with your setup).
- The fullscreen output request depends on the compositor. If it is ignored, collect `swaymsg -t get_outputs`
  and the logs before adding a device-specific routing rule. No fixed DSI connector names are assumed.

## Troubleshooting

| Problem | What to do |
| --- | --- |
| `FalloutNV.exe is not the Steam 1.4.0.525 exe` | Verify the game files in Steam. A patched exe (4GB patcher, mod tools) is not supported. |
| Steamless produced no output | Wine Mono is missing. Run `WINEPREFIX=$PWD/wineprefix wine uninstaller` once and install Mono, or install your distro's `wine-mono`. |
| Compiler killed / out of memory | `FNV_JOBS=2 ./build.sh` |
| Windows problems | See [WINDOWS.md](WINDOWS.md), "Troubleshooting". |
| Fallout New Vegas is not in Ports | Check that `Fallout New Vegas.sh` is directly in `roms/ports` (not in a subfolder) and restart the device. |
| Black screen, back to the menu | Read `roms/ports/fnv/play.log` (and `play.out`). |

## If the build breaks

The script pins every download to a fixed version, so it should keep working. Things that can still break it, and
what to change:

- **A download moved** (the Arm toolchain, Steamless, a GitHub repository or the Debian packages): update the URL at
  the top of `build.sh` or in `setup/fetch_sysroot.py` (Debian moves old releases to `archive.debian.org`; pass
  `--mirror`).
- **A newer clang rejects the code**: install the clang version listed above, or fix the reported line.
- **A ROCKNIX update changes the system libraries**: the binary links against `libSDL2-2.0.so.0`, `libEGL.so.1`,
  `libGLESv2.so.2` and glibc 2.38 or newer, and loads `libvorbisfile.so.3` and `libmpg123.so.0` at run time. If the
  game no longer starts after an update, `play.out` names the missing library or symbol. Rebuild against matching
  libraries (`setup/fetch_sysroot.py --suite`, or copy them from the device into `sysroot-aarch64-panfrost/lib`).

`build.sh` is short and each step is a separate block, so you can also run the steps by hand:

```sh
# from the repository folder, after build.sh has downloaded the tools (step 1)
export FNV_DECOMP=$PWD/fnv_decomp
cd recomp
../venv/bin/python -B tools/recomp.py --exe ../game/FalloutNV.exe --shards 64      # x86 -> C++ (out/recomp/)
../venv/bin/python -B tools/gen_import_table.py --exe ../game/FalloutNV.exe
cp port/pregen/*.inc out/recomp/
FNV_TARGET=aarch64 FNV_GFX=1 FNV_VARIANT=a64gfx python3 -B tools/recomp_build_linux.py   # -> out/recomp/linux_aarch64_a64gfx/fnv_linux
```

The binary goes to `output/fnv/fnv_a64gfx` (`llvm-objcopy --strip-debug` makes it smaller). The texture and archive
steps are in `build.sh` under "texture pack and shrunk archives".

Using an AI assistant to fix a build: give it this README, `build.sh` and `AGENTS.md`. `AGENTS.md` is the project's
development log: it explains every part of the port, the build system and the device, and records how earlier problems
were solved.

## How it works

- `recomp/` is a fork of [SgtMetz/fnv-web-recomp](https://github.com/SgtMetz/fnv-web-recomp) (MIT), which
  recompiles the game for the browser. This port adds the Linux host, the GLES renderer and the ARM work.
  - `recomp/tools/recomp.py`: the x86 → C++ lifter. It uses names and function boundaries from fnv_decomp.
  - `recomp/port/recomp/`: the runtime and platform layer.
    - `host_linux*.cpp`: process, window, input
    - `gfx_gles.cpp` and `gfx_d3dbc.cpp`: D3D9 → GLES 3, with a shader translator
    - `pal_*.cpp`: Win32, DirectSound, DirectShow and XInput emulation
    - `fnv_hooks.cpp`: game-specific fixes and the added menu options
  - `recomp/tools/recomp_build_linux.py`: ARM64 cross-build and compiler options.
  - `recomp/tools/texpack/`: the ETC2 texture packer. `recomp/tools/mobile_archives.py` shrinks the archives.
- `scripts/device/`: the launcher, plus test and benchmark scripts that run on the device.
- `AGENTS.md`: fork scope and validation rules.

## Legal

Fallout: New Vegas is © Bethesda Softworks / ZeniMax. This project is not affiliated with or endorsed by them.
Nothing from the game is in this repository: no exe, no data, no recompiled code and no textures. Everything is
generated from a copy you own, on your machine. Do not share the generated `output/`, `game/`, `work/` or
`recomp/out/` folders: they contain the game, or code recompiled from it.

The code is MIT-licensed (`LICENSE`, `recomp/LICENSE`, and `recomp/NOTICE` for its scope). fnv_decomp is CC0. etcpak
is BSD-3. Steamless (CC BY-NC-ND 4.0) is downloaded and run by the script but not redistributed.
