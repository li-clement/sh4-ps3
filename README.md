# Silent Hill 4: The Room — PS3 Native Port (PSL1GHT)

**English** | [中文](README_ZH.md)

> **Status: Boots and renders continuously in RPCS3; not yet verified on real PS3 (CFW) hardware. This repository contains no copyrighted game files.**

![Silent Hill 4: The Room title screen running in RPCS3](docs/screenshot_title.png)

---

## Overview

This project statically recompiles the GOG PC release of *Silent Hill 4: The Room* (`SILENT HILL 4.exe`, 32-bit x86) into C using [xboxrecomp](third_party/xboxrecomp), and cross-compiles it with **PSL1GHT** to run natively on the PlayStation 3 Cell PPU.

It is **not an emulator**: the game's original machine code is translated function-by-function into C, while the Windows APIs it expects (Direct3D 8, DirectSound, DirectInput, kernel32, user32, DirectShow) are reimplemented in [src/](src) on top of PS3 native libraries—**RSX / `libgcm`** for graphics, **`libaudio`** for audio, and **`io/pad`** for controller input and rumble.

The runtime started from cutarev's [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) (Nintendo Switch) and was adapted for PS3:
- [src/runtime/host_ps3.c](src/runtime/host_ps3.c): PPU threading and segmented 32-bit guest memory mapping
- [src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c): Direct3D 8 → RSX (`libgcm`) rendering backend
- [Makefile.ps3](Makefile.ps3): PS3 build entry point (including NV40 shader compilation and `make_self` packaging)

---

## Current Status & Recent Progress

- **RPCS3**: Boots into the game, plays cutscenes, and transitions across rooms/areas stably at `1280x720` with `hor+` widescreen fix active (all known soft-locks, FIFO hangs, and out-of-memory crashes resolved).
- **RSX Hardware Shaders, Command Buffer & Brightness Fix**:
  - Offloaded all 210 `vs_1_1` shaders to native RSX hardware vertex programs (NV40 microcode) via `tools/gen_ps3_vs.py`.
  - Added `MODULATE2X` ([shaders/sh4_fp2x.fpa](shaders/sh4_fp2x.fpa)) and `MODULATE4X` ([shaders/sh4_fp4x.fpa](shaders/sh4_fp4x.fpa)) fragment shaders to match the game's lighting and texture modulation stages.
  - Implemented `IDirect3DDevice8::SetGammaRamp` wired to a zero-copy multiplicative blend pass (`GCM_DST_COLOR + GCM_ONE`) in `dev_Present`, preserving pure black pixels while enabling in-game brightness adjustment.
  - Added mid-frame RSX command buffer wrapping (`rsx_fifo_wrap_now()` / `rsx_fifo_ensure()` at the 448 KB safe threshold across draws, constant uploads, clears, and `dev_Present`), preventing `librsx` default callback deadlocks during heavy scene transitions.
- **Guest Memory & VRAM Fallback**:
  - Expanded the PS3 guest heap up to **150 MB** by reclaiming idle C-heap slack into a second contiguous segment ([src/runtime/host_ps3.c](src/runtime/host_ps3.c)) with sentinel-guarded `best-fit` allocation, tail shrinking, and quarantine flushing ([src/runtime/rt_core.c](src/runtime/rt_core.c)).
  - Added high-end RSX VRAM fallback (`vram_guest_alloc_high()`, `vram_blks` expanded to 512) for small D3D8 shadow resources when XDR main memory is tight.
- **Audio, Input & FMVs**: `libaudio` 48 kHz stereo output, `io/pad` port 0 (with deadzone & rumble), and `movie/*.pac` MPEG-1 + MP2 audio FMV playback (via `pl_mpeg` in [src/win32/dshow.c](src/win32/dshow.c)) are all working.
- **Real Hardware**: Untested on physical PS3 hardware. Output is a PSL1GHT SELF (`make_self`) or NPDRM PKG ([build_pkg.py](build_pkg.py)), which requires CFW (custom firmware).
- **Debugging**: No crash backtrace is available on PS3; inspect `TTY.log` / stderr for diagnostics.

---

## Building

### One-Click PS3 PKG (macOS & Windows)

Once you have your GOG *Silent Hill 4* folder ready and `ps3toolchain` + `PSL1GHT` installed, run [build_pkg.py](build_pkg.py) to automatically run static recompilation (if needed), compile the PS3 binary, and package a ready-to-install `.pkg` (`SH4PS3001`):

```sh
# Full PKG (includes EBOOT.BIN, sh4.exe, data/, demo/, sound/, movie/)
python3 build_pkg.py --game-dir "/path/to/Silent Hill 4"

# Lite PKG (~8.5 MB launcher only; copy data/demo/sound/movie to /dev_hdd0/game/SH4PS3001/USRDIR/ via FTP)
python3 build_pkg.py --game-dir "/path/to/Silent Hill 4" --lite
```

- Works natively on **macOS**, **Linux**, and **Windows** (automatically detects `PS3DEV`, falls back to parallel Python compilation if `make` is unavailable).
- Useful flags: `--no-movie` (skips `movie/` to save ~620 MB), `--resolution 1280x720`, `--ps3dev <path>`, `--regen`, `--clean`.

### Manual Build

Generated recompiled sources (`src/recomp/gen/`) are not checked into git. You must regenerate them from your own `SILENT HILL 4.exe` first, then build the PS3 binary:

```sh
python3 -m venv .venv && .venv/bin/pip install capstone
cp "/path/to/Silent Hill 4/SILENT HILL 4.exe" game/sh4.exe
ROOT=$PWD sh tools/regen.sh    # exe -> src/recomp/gen (~6 min)
make -f Makefile.ps3           # ~10 min -> sh4-ps3.elf & sh4-ps3.self
```

### Build Notes

- **Recompilation pipeline ([tools/regen.sh](tools/regen.sh))**: Runs xboxrecomp stages: PE section realignment → widescreen constant patching → PE-to-XBE conversion → disassembly → ABI analysis → function-by-function C lifting. Manual overrides in [src/game/sh4.c](src/game/sh4.c) are excluded via `--exclude-manual` (originals remain available as `sub_XXXX_gen` when needed).
- **Toolchain**: Requires `ps3toolchain` + `PSL1GHT` (defaults to `~/ps3dev`; override with `make -f Makefile.ps3 PS3DEV=/path/to/ps3dev`), using `ppu-gcc`, `ppu-as`, `cgcomp`, `bin2s`, `sprxlinker`, and `make_self`.
- **Shaders**: [shaders/sh4_vp.vpa](shaders/sh4_vp.vpa), [shaders/sh4_fp.fpa](shaders/sh4_fp.fpa), [shaders/sh4_fp2x.fpa](shaders/sh4_fp2x.fpa), and [shaders/sh4_fp4x.fpa](shaders/sh4_fp4x.fpa) are compiled with `cgcomp` to NV40 microcode, converted via `bin2s`, and linked into the ELF.
- **Desktop build**: [CMakeLists.txt](CMakeLists.txt) (SDL2 + OpenGL) remains in the repo for debugging guest logic on Linux/macOS; always use `Makefile.ps3` for PS3 builds.

---

## Running

### 1. Game Directory Layout

On startup, the binary checks the executable's directory (e.g. `/app_home`) for `sh4.exe`; if missing, it falls back to `/dev_hdd0/game/SH4PS3001/USRDIR`, then `chdir`s into that directory for all asset, save, and log paths.

Place `sh4-ps3.self` alongside your GOG game files:

```text
sh4.exe          "SILENT HILL 4.exe" from the GOG install, renamed
input.ini
sh4_caps.dat
data/            ~1.2 GB
demo/            ~1.7 GB
sound/           ~35 MB
movie/           optional, ~620 MB (currently skipped)
save/            empty directory
sh4.ini          optional config file
```

### 2. RPCS3 Headless Runner

[tools/rpcs3_run.sh](tools/rpcs3_run.sh) launches `sh4-ps3.self` headlessly on macOS, clears TTY logs, waits for a target log pattern (default `frame=150`), exit, or timeout, and prints the TTY tail. Set `SHOT=/tmp/x.png` to capture a screenshot before exit:

```sh
SHOT=/tmp/shot.png tools/rpcs3_run.sh dev_Present 300
```

### 3. `sh4.ini` Options

```ini
resolution=1280x720
trace=0
```

- `resolution`: Defaults to `1280x720` (supported range: `320x240` to `1920x1440`). Controls video output mode, render resolution, and widescreen aspect calculations.
- `trace`: Set to `1` to log every bridged Win32/D3D8 call (very slow; for API debugging only).
- All logs go to `stderr` (`TTY.log` in RPCS3, TTY on real hardware). Legacy Switch/Linux keys (`log=`, `cores=`) are ignored on PS3.

---

## Widescreen Fix

Ported from ThirteenAG's [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack):
- Renders at `resolution=` from `sh4.ini`, ignoring the in-game Resolution setting.
- For aspect ratios wider than `4:3`, expands the camera horizontally (`hor+`), keeps menus/HUD/text centered in a `4:3` safe area, stretches full-screen fades/filters to fill the screen, and skips `4:3` letterbox bars and a few broken screen-space effects.
- Implemented primarily in [src/game/sh4.c](src/game/sh4.c) (distinguished by caller return address) plus immediate patches in [tools/patch_exe.py](tools/patch_exe.py).
- At `resolution=640x480` or any `4:3` resolution, all values revert to stock `4:3` behavior.

---

## PS3 Implementation Details

- **Guest Memory**: Maps the 32-bit Xbox/x86 address space in 1 MB segments onto PS3 memory (16 MB image region + adaptive heap between 138–184 MB; 160 MB in RPCS3), preventing cross-segment `memcpy` from corrupting the host heap.
- **RSX Pipeline**: Translates D3D8 COM calls to `libgcm` commands, uploads DXT1/DXT3/DXT5 and uncompressed textures natively, and double-buffers framebuffers. Vertex positions are transformed using `vs_1_1` constants (3D MVP or 2D scale/bias) before entering `sh4_vp.vpa`, while fragment shading switches between `sh4_fp`, `sh4_fp2x`, and `sh4_fp4x` based on `D3DTSS_COLOROP`.
- **Threading**: 1:1 mapping from guest threads to PPU threads, implementing Win32 `SuspendThread`/`ResumeThread` via mutex + condition variable (Cell has a single physical PPU core; no thread pinning).

---

## Differences from `sh3-nx`

- **PS3 backend**: [src/runtime/host_ps3.c](src/runtime/host_ps3.c), [src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c), `libaudio` path in [src/win32/dsound.c](src/win32/dsound.c), `io/pad` path in [src/win32/dinput.c](src/win32/dinput.c), [shaders/](shaders), [Makefile.ps3](Makefile.ps3), and [tools/rpcs3_run.sh](tools/rpcs3_run.sh).
- **PE realignment ([tools/realign_pe.py](tools/realign_pe.py))**: Aligns the `0x200`-aligned GOG executable so section file offsets match RVAs.
- **CRT overrides ([src/game/sh4.c](src/game/sh4.c))**: Replaces two statically linked CRT `memcpy` routines (`0x57FE90`, `0x576BC0`) with manual implementations.
- **Additional Win32 shims**: `GetVersion`, `RtlUnwind`, `MsgWaitForMultipleObjects`, `GetQueueStatus`, `PostThreadMessageA`, `GetDesktopWindow`, `DestroyWindow`, `UnregisterClassA`, `GetWindowPlacement`, `GetClientRect`, `RegSetValueExA`, `RegDeleteValueA`, and `ImmAssociateContextEx`.
- **Registry & optional DLLs**: `SOFTWARE\Konami\SILENT HILL 4\1.00.000` opens cleanly with empty values so the game uses defaults; `CheckSpec.dll` and `drc.dll` are intentionally unbridged (`LoadLibraryA` returns `NULL`, which the game skips gracefully).
- **DirectShow FMV decoder ([src/win32/dshow.c](src/win32/dshow.c))**: Decodes MPEG-1 video and MP2 audio from `movie/*.pac` via `pl_mpeg`, resamples audio to 48 kHz into `dsound`, and feeds frames into the game's video renderer filter.
- **CPU feature fallback**: D3DX 3DNow! and SSE2 paths in the executable are left as lifter stubs; the runtime reports neither extension so the game executes the standard x87 path.

---

## Known Limitations

- **Real PS3 hardware (CFW) untested**: All verification so far has been in RPCS3; guest heap size, C heap reserve, and RSX VRAM budgets may still require tuning on physical hardware.
- **Partial D3D8 coverage**: [src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c) implements the subset used by this title (including 210 hardware-offloaded `vs_1_1` vertex programs, `ps_1_1` constant alpha overlays, swizzled/mipped textures, cubemap uploads, and 1x/2x/4x modulation), but does not implement hardware stencil buffers, user clip planes, or arbitrary multi-stage blending.
- **No crash backtrace**: Rely on `TTY.log` / `RPCS3.log` for diagnostics on PS3.

---

## What's Not in This Repo

Game assets, the GOG installer/extracted files, generated `src/recomp/gen/` sources, and build outputs (`.elf`, `.self`) are excluded via [.gitignore](.gitignore). Bring your own legal GOG copy of *Silent Hill 4: The Room* and build locally.

---

## Credits

- **cutarev**: [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) runtime, tooling, and xboxrecomp patches.
- **sp00nznet**: [xboxrecomp](third_party/xboxrecomp) x86-to-C static recompiler.
- **ThirteenAG**: [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack).
- **PSL1GHT / ps3toolchain** and **RPCS3**.
