# Gex: The Media Dimension Collection (Native PC Recompilation — Windows & Linux)

<a href="https://recomplauncher.com"><img alt="Get it on RecompLauncher" src="https://shields.io" height="36"></a>

Native static recompilations of **Gex 64: Enter the Gecko (`NX2E`)** (**Windows & Linux**) and **Gex 3: Deep Cover Gecko (`NX3E`)** (**Windows**), featuring a hardware GPU renderer (**Direct3D 11** on Windows, **OpenGL 3.3 Core** on Linux), N64 3-point texture filtering, 1x–3x internal resolution scaling, unstretched widescreen & 4:3 modes, Controller Pak saves, Rumble Pak vibration, automatic discrete GPU selection, and a unified auto-building launcher.

> **Legal Notice:** This repository and its releases contain **zero copyrighted ROM files or game assets**. You must supply your own legally dumped `.z64` / `.n64` / `.v64` ROM files.

---

## Quick Start (Windows & Linux)

1. Place your legally dumped **Gex 64 (`NX2E`)** and/or **Gex 3 (`NX3E`)** ROM files into the `N64_ROMs/` folder (or click **PLAY** / **BUILD** in the launcher to select whichever game you own—single-ROM setups are fully supported).
2. **On Windows:** Run **`GexLauncher.exe`** (supports both **Gex 64** and **Gex 3**).  
   **On Linux:** Run **`./recomp_gpu_launch.sh ./GexLauncher`** or **`./NX2E_Recomp`** (native Linux build for **Gex 64: Enter the Gecko**—no Wine or Proton required).
3. Choose your preferred **Display Resolution** (`Auto` or `640x480`–`3840x2160`), **Internal Scale** (`1x`–`3x`), **Texture Filtering**, and **Aspect Ratio**, then click **`PLAY GEX 64`** (or **`PLAY GEX 3`** on Windows).

### Building from Source

* **Windows:** Windows 10/11 with Visual Studio 2022 C++ Desktop Build Tools and CMake 3.24+.
* **Linux:** GCC 13+ / Clang 17+, CMake 3.24+, Ninja, `SDL3`, and OpenGL development headers (`cmake -S Gex64_Recomp -B build -G Ninja && ninja -C build`).

---

## Hotkeys

| Key | Action |
| :--- | :--- |
| **`Alt + Enter`** or **`F11`** | Toggle Borderless Fullscreen / Windowed |
| **`F5`** | Cycle Internal Render Scale (`1x` → `2x` → `3x`) |
| **`F6`** | Cycle Texture Filtering (`N64 3-Point` → `Nearest` → `Auto`) |
| **`F7`** | Toggle Aspect Ratio (`Widescreen` ↔ `4:3 Pillarboxed`) |
| **`F1` – `F4`** | Switch Controller Pak Memory Banks (`Bank 1` – `Bank 4`) |

---

## Controls & Controller Support

* **Gamepads (Windows & Linux):** Full plug-and-play support via XInput / Windows Raw Input HID and native Linux `SDL3` Gamepad (`evdev`), including DualSense, DualShock 4, Xbox, and Switch Pro controllers with Rumble Pak vibration.
* **Keyboard Defaults:**
  * **Move (Analog Stick):** Arrow Keys (or `W` / `A` / `S` / `D` on Linux)
  * **A (Jump):** `Z` (or `Space` on Linux)
  * **B (Tail Whip / Attack):** `X`
  * **Z-Trigger (Crouch / Tongue):** `C` or `Left Ctrl`
  * **Start:** `Enter`
  * **C-Buttons (Camera):** `I` / `J` / `K` / `L`
  * **L / R:** `Q` / `E`

## Support
[![PayPal](https://shields.io)](https://paypal.me/DurstTerr)
