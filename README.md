# Gex: The Media Dimension Collection (Native N64 PC Recompilation)

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com" height="48"></picture></a>

Native static recompilations of **Gex 64: Enter the Gecko (`NX2E`)** and **Gex 3: Deep Cover Gecko (`NX3E`)** for Windows PC, featuring a Direct3D 11 hardware GPU renderer, N64 3-point texture filtering, 1x–3x internal resolution scaling, unstretched widescreen & 4:3 modes, Controller Pak saves, XInput Rumble Pak vibration, and a unified auto-building launcher.

> **Legal Notice:** This release contains **zero copyrighted ROM files or game assets**. You must supply your own legally dumped `.z64` / `.n64` / `.v64` ROM files.

---

## Quick Start

1. Place your legally dumped **Gex 64 (`NX2E`)** and/or **Gex 3 (`NX3E`)** ROM files into the `N64_ROMs\` folder (or simply click **PLAY** / **BUILD** in the launcher to select them via the file picker).
2. Double-click **`GexLauncher.exe`** and choose your preferred **Display Resolution** (`Auto` or `640x480`–`3840x2160`), **Internal Scale** (`1x`–`3x`), **Texture Smoothing**, and **Aspect Ratio**.
3. Click **`PLAY GEX 64`** or **`PLAY GEX 3`** — the launcher will automatically recompile your ROM into native C++, build the Release executable (`NX2E_Recomp.exe` / `NX3E_Recomp.exe`), and launch the game!

*(Building from source requires Windows 10/11 with Visual Studio 2022 C++ Desktop Build Tools and CMake installed.)*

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

- **Xbox / XInput Controllers:** Full plug-and-play support including Rumble Pak vibration.
- **PlayStation (DualShock 4 / DualSense) & Nintendo (Switch Pro / N64 NSO):** Supported natively via Windows Raw Input HID *(Note: implemented via standard HID profiles, not yet hardware-tested)*.
- **Keyboard Defaults:**
  - **Move (Analog Stick):** Arrow Keys
  - **A (Jump):** `Z`
  - **B (Tail Whip / Attack):** `X`
  - **Z-Trigger (Crouch / Tongue):** `C` or `Space`
  - **Start:** `Enter`
  - **C-Buttons (Camera):** `I` / `J` / `K` / `L`
  - **L / R:** `Q` / `E`
  - **D-Pad:** `W` / `A` / `S` / `D`