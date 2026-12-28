# Commandos 2: Men of Courage — Native Android Port (ARM64) | No Emulator

[![Platform](https://img.shields.io/badge/Platform-Android%208.0%2B%20(ARM64)-3DDC84?logo=android&logoColor=white)](#system-requirements)
[![Architecture](https://img.shields.io/badge/Architecture-arm64--v8a%20Native-blue)](#architecture)
[![Graphics](https://img.shields.io/badge/Graphics-OpenGL%20ES%203.0%20%2B%20SDL2-5586A4)](#key-features)
[![No Emulator](https://img.shields.io/badge/Runtime-100%25%20Native%20(No%20Emulator)-brightgreen)](#native-vs-emulator)
[![License](https://img.shields.io/badge/License-MIT%20(Clean--Room%20Code)-yellow)](LICENSE)

> **100% Native Android ARM64 Port & Static Binary Recompilation Toolchain for *Commandos 2: Men of Courage* by JoyTxis** — runs directly as native 64-bit ARM64 C++20 machine code using **OpenGL ES 3.0** and **SDL2**, with **zero emulator overhead** (no Winlator, no Wine, no Box64, no ExaGear).

![Commandos 2 Native Android Port — Fullscreen 20:9 Gameplay](docs/screenshots/gameplay-fullscreen-20-9.png)

---

## Why Native (No Emulator)?

Instead of running an x86 Windows translation layer on your phone, this project deterministically lifts your legally owned Windows `comm2.exe` (v1.20 GOG/retail) into sharded C++20 translation units, compiles them natively for `arm64-v8a` with Android NDK Clang (`-O2`), and maps DirectDraw 1, DirectSound, DirectInput 7, and Win32 APIs directly to **OpenGL ES 3.0** and **SDL2**.

| Feature | **Native Static Recompilation (This Project)** | Winlator / Box64 / Wine |
|---|---|---|
| **Execution** | Native `arm64-v8a` machine code (`libmain.so`) | Dynamic x86-to-ARM JIT + Wine container |
| **Mid-Range Snapdragon 665** | Locked native 25 FPS engine tick, low heat | Heavy CPU overhead, stutter & thermal throttle |
| **Aspect Ratio** | Live native `4:3` / `16:9` / `FULL` (20:9, 1:1 pixels) | Stretched or manual INI edits |
| **Touch Controls & Cheats** | Built-in RTS touch overlay + Official Cheats menu | Generic virtual mouse overlays |
| **RAM & Storage Overhead** | ~14 MB engine APK (plus your PC game files) | 1–3 GB Wine/container runtime overhead |

---

## Key Features

- **100% Deterministic Static Binary Lifter (`tools/lift_comm2.py`):** Preserves the exact 32-bit guest memory arena (`0x00400000..0x00C20FFF`) inside a 4 GiB flat 64-bit guest arena, keeping original AI, physics, pathfinding, `.PCK`/`.Y64` loaders, and mission scripts completely intact.
- **Crisp OpenGL ES 3.0 `GL_RGB565` Renderer (`src/gfx/ddraw_gles3.cpp`):** Minimal `IDirectDraw` v1 + `IDirectDrawSurface` v1 implementation presenting via a single aspect-correct `GL_UNSIGNED_SHORT_5_6_5` textured quad with coalesced cursor blits (zero flicker on touch).
- **Live Non-Flat Fullscreen Switcher (`4:3` / `16:9` / `FULL`):** Tap the aspect pill anytime mid-mission to switch live between `1024×768` (`4:3`), `1280×720` (`16:9`), and native device `FULL` (e.g., `1280×576` on `2400×1080` 20:9 displays) using the game's own internal resolution switcher (`fn_00402120`) — **true widescreen field of view with 1:1 square pixels and zero stretched/flat distortion**.
- **Full 24-Channel DirectSound Audio (`src/audio/dsound_sdl.cpp`):** 22050 Hz 16-bit stereo PCM software mixer with linear resampling, soft-knee limiter, and full `IDirectSoundNotify` completion recycling (music, footsteps, gunfire, enemy voices, and explosions play without channel leaks or cutoffs).
- **Built-In Tactical Touch Overlay (`Comm2Activity.java`):**
  - Single-tap = Left Click, two-finger tap (or `LMB`/`RMB` pill) = Right Click, drag (or `PAN` pill) = smooth camera pan.
  - Toggleable `HUD` overlay with `CTRL`, `SHIFT`, `ALT`, `TAB`, `SPACE`, `ESC`, and Commando `1–9` quick-select hotkeys.
- **Compact Toggleable Official Cheats Menu (`CHT` pill):** Exposes all official built-in `comm2.exe` (`GONZOANDJON`) cheats live in a small collapsible overlay:
  - **Cheat Mode (`GONZOANDJON`)** — master switch
  - **God Mode (`Ctrl + I`)** — invincible Commandos & Allies (shows official red `I` badge)
  - **Invisibility (`Ctrl + V`)** — enemies ignore your squad (shows official red `V` badge)
  - **Tap-to-Teleport (`Shift + X`)** — arms map-tap teleport for the selected Commando
  - **Show FPS (`Ctrl + -`)** — engine version & live FPS/frame-time counter
  - **Switch Area (`Home` / `End`)** — cycle interior/exterior scenario views
  - **Complete Mission (`Ctrl + Shift + N`)** — instant victory with 2-tap confirmation
- **Dual APK Build Modes (`build_android.ps1`):** Build a lightweight **~14 MB** engine APK (`comm2-arm64.apk`) or pass `-Full` to bundle your own local PC data files into a self-extracting standalone APK (`comm2-arm64-full.apk`) with a first-launch progress screen.

<details>
<summary>First-Launch Auto-Extractor Preview (Local Standalone Build)</summary>

![First-Launch Auto-Extraction Overlay](docs/screenshots/first-launch-setup.png)

</details>

---

## Tested Real-Device Performance

| Metric | Result |
|---|---|
| **Test Device** | Vivo V2424 — Qualcomm Snapdragon 665 (`Adreno 610`), `2400×1080` (20:9), Android 16 |
| **In-Game Frame Rate** | Locked native 25.00 FPS (`40.0 ms` engine tick) across menus & missions |
| **Native Fullscreen Mode** | `1280×576` RGB565 → `2400×1080` edge-to-edge (exact `1.875×` uniform scale) |
| **Audio** | 22050 Hz stereo music + 11025 Hz SFX, 500+ consecutive cues verified without dropouts |

---

## System Requirements

### Android Device
- **OS:** Android 8.0 Oreo (API 26) or newer
- **CPU:** 64-bit ARM64 (`arm64-v8a`)
- **GPU:** OpenGL ES 3.0 compatible (Adreno, Mali, PowerVR, Xclipse)
- **Storage:** ~2.1 GB free space for your PC game data files
- **Game Data:** A legally owned Windows PC copy of *Commandos 2: Men of Courage* (GOG / Steam / retail v1.20)

### Build Machine (Windows / Linux)
- **Python 3.10+** (`pip install -r requirements.txt` for `iced-x86`)
- **Android SDK & NDK** (API 26–35, `build-tools` 35.0.0+, NDK r26+)
- **JDK 11+** (`javac`, `keytool`, `java`)
- **SDL2 2.30.11** Android source (`android-project/app/src/main/java/org/libsdl/app`) + prebuilt `arm64-v8a` `libSDL2.so`

---

## Build From Source (Bring Your Own Game Files)

> **Important:** This repository contains **zero copyrighted game files** and **zero pre-lifted `comm2.exe` source files**. You generate `src/lifted/` locally from your own legally owned copy of `comm2.exe`.

### 1. Clone & Install Python Dependencies

```bash
git clone https://github.com/RedClient231/Commandos-2-Android-Native.git
cd Commandos-2-Android-Native
pip install -r requirements.txt
```

### 2. Lift Your Legal Copy of `comm2.exe` into Sharded C++20

```powershell
python tools/lift_comm2.py "C:\GOG Games\Commandos 2\comm2.exe"
```

This deterministically emits sharded C++20 files (~250 functions per shard) into `src/lifted/` using `tools/ghidra_functions.json` and `tools/iat_map.json`.

### 3. Provide SDL2 for Android (`arm64-v8a`)

Place SDL2 2.30.11 under `third_party/SDL2-2.30.11` and your compiled ARM64 `libSDL2.so` at `build/sdl2_arm64/libSDL2.so` (or set `$env:SDL2_ANDROID_DIR` and `$env:SDL2_SO`).

### 4. Build the Android APK

**Option A — Lightweight Engine APK (`dist\comm2-arm64.apk`, ~14 MB):**

```powershell
.\build_android.ps1 -Opt -O2
adb install -r dist\comm2-arm64.apk
```

Then copy your PC game files (`comm2.exe`, `DATA.PCK`, `DATA2.PCK`, `DATA/`, `OUTPUT/`) to `/sdcard/Android/data/com.comm2.port/files/`.

**Option B — Local Self-Extracting Full APK (`dist\comm2-arm64-full.apk`, personal use only):**

```powershell
.\build_android.ps1 -Opt -O2 -Full -GameDir "C:\GOG Games\Commandos 2"
adb install -r dist\comm2-arm64-full.apk
```

On first launch, the app automatically extracts your bundled data to `Android/data/com.comm2.port/files/` with a progress bar and preserves existing `OUTPUT/` saves on future upgrades.

---

## Repository Architecture

Every subsystem is cleanly separated so you can inspect, debug, or extend any part of the port independently:

```text
├── build_android.ps1               # End-to-end NDK + aapt2 + d8 + zipalign + apksigner pipeline
├── requirements.txt                # Python dependencies (iced-x86)
├── tools/
│   ├── lift_comm2.py               # Deterministic x86-32 PE -> sharded C++20 static binary lifter
│   ├── build_parallel.py           # Parallel NDK Clang (-O2) shard compiler & linker
│   ├── ghidra_functions.json       # Function boundary address metadata for lifting
│   └── iat_map.json                # Win32 / DirectX IAT import address map
├── src/
│   ├── main_android.cpp            # SDL_main entry point, PE memory mapper, and JNI bridge
│   ├── cpu/
│   │   ├── cpu.hpp                 # x86-32 register, flag, x87 FPU, and ALU runtime
│   │   └── guest_arena.cpp         # 4 GiB flat guest virtual address arena & thread stacks
│   ├── gfx/
│   │   └── ddraw_gles3.cpp         # DirectDraw 1 -> GLES3 RGB565, aspect switcher, touch & cheats bridge
│   ├── audio/
│   │   └── dsound_sdl.cpp          # 24-ch DirectSound PCM mixer + IDirectSoundNotify -> SDL2 Audio
│   ├── input/
│   │   └── dinput_sdl.cpp          # DirectInput 7 mouse + Win32 keyboard input shims
│   └── win32/
│       ├── win32_common.hpp        # Shared subsystem declarations & COM helpers
│       ├── win32_shims.cpp         # Win32 kernel/user/gdi/registry/COM/thread shims
│       └── vfs.cpp                 # Case-insensitive Windows -> Android path VFS
└── android/
    ├── PackApk.java                # Streaming APK asset packager (light & full modes)
    └── app/src/main/
        ├── AndroidManifest.xml
        └── java/com/comm2/port/
            └── Comm2Activity.java  # Touch HUD, 4:3/16:9/FULL switcher, Official Cheats & asset extractor
```

---

## Frequently Asked Questions (FAQ)

### Does this Commandos 2 Android port use Winlator, Wine, or Box64?
No. It compiles lifted C++20 directly into native `arm64-v8a` machine code (`libmain.so`) running on Android's native OpenGL ES 3.0 and SDL2 Audio stack.

### How do I switch to widescreen / fullscreen without stretched graphics?
Tap the **`4:3` / `16:9` / `FULL`** pill on the right edge during any mission. In `FULL` mode, the game dynamically switches its own internal resolution (for example, `1280×576` on `2400×1080` phones) so your field of view expands horizontally with crisp 1:1 square pixels.

### How do I use official Commandos 2 cheat codes on Android?
Tap the **`CHT`** pill on the right edge to toggle the compact **Official Cheats** overlay. Every option directly drives `comm2.exe`'s own official `GONZOANDJON` flags and handlers (`Ctrl+I`, `Ctrl+V`, `Shift+X`, `Ctrl+-`, `Home`/`End`, `Ctrl+Shift+N`).

### Where do I get the game files?
Purchase *Commandos 2: Men of Courage* legally on **GOG.com** or **Steam**, install it on PC, and supply your own `comm2.exe`, `DATA.PCK`, `DATA2.PCK`, `DATA/`, and `OUTPUT/` files.

---

## Legal Disclaimer

This project is an independent open-source compatibility and static-recompilation research project by **JoyTxis**. *Commandos 2: Men of Courage* is © Pyro Studios / Kalypso Media Digital. No copyrighted game assets or original executables are hosted in this repository. See [LICENSE](LICENSE) for full details.
