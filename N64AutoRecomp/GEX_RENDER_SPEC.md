# Task: Make Gex 64 - Enter the Gecko Render & Playable via GLideN64.dll

## Project Paths
- Runtime & Toolkit Root: `D:\Recompile Projects\N64AutoRecomp`
- Recompiled Game Project: `D:\Recompile Projects\Gex64_Recomp`
- ROM Path: `D:\Recompile Projects\N64_ROMs\Gex 64 - Enter the Gecko (USA).n64`
- Build Command (32-bit Win32 to match Project64 3.0's `GLideN64.dll`):
  `cmake --build "D:\Recompile Projects\Gex64_Recomp\build" --config Release`
- Executable & Trace Log:
  `D:\Recompile Projects\Gex64_Recomp\build\Release\NX2E_Recomp.exe`
  `D:\Recompile Projects\Gex64_Recomp\build\Release\runtime_trace.log`

## Current State & What Works
1. `ZilmarGfxBridge` (`include/n64_runtime/zilmar_gfx.hpp`, `src/n64_runtime/zilmar_gfx.cpp`) successfully loads `GLideN64.dll` and logs `[GFX_PLUGIN] GLideN64.dll initialized & RomOpen() succeeded!`.
2. `osMemSize` (`0x80000318`) is set to `0x00400000` (4 MB, matching `Project64.rdb`).
3. In `boot_segment_00.cpp`:
   - `func_8003B804` (`0x8003b804`) is the main 60Hz game loop.
   - `func_8003BB78` (`0x8003bb78`) is the master scene renderer; it enters the 3D game engine when `*(int32_t*)0x80154718 == 0` and `*(int32_t*)0x80070134 == 2`.
   - `osSendMesg` (`runtime_core.cpp`) intercepts graphics `OSTask` structs (`w0 == 1`, `data_ptr` at `+0x30`) and passes `&rdram_[msg_phys]` to `gliden64_.process_dlist(...)`.

## Remaining Issues to Fix
1. **Scheduler Starvation (`os_scheduler.hpp` / `os_scheduler.cpp` / `runtime_core.cpp`):**
   - `libultra` internal daemon threads (`prio >= 100`, such as `0x8005bc00` prio 150) must not starve game threads (`0x8003b5f8` prio 14, `0x800354e0` prio 12 `mainproc`, `0x8003bfb8` prio 9 render).
   - Ensure `osRecvMesg` blocks game threads cleanly and resumes them when `VI` (4), `SI` (5), `SP` (9), `DP` (14), or `osSendMesg` posts a message, without re-entering threads from their entry point if they already initialized their queues.
2. **GLideN64 Frame Delivery (`zilmar_gfx.cpp` / `runtime_core.cpp`):**
   - Ensure every graphics `OSTask` (`type == 1`) calls `gliden64_.process_dlist(...)` and every VI frame calls `gliden64_.update_screen(fb_phys_)`, logging `[GFX_TASK]` in `runtime_trace.log`.
   - Verify `MemoryBswaped` and `VI_*` registers in `zilmar_gfx.cpp` match `GLideN64.dll`'s expectations so 3D frames display instead of a black/white screen.
3. **Playable Input (`win32_display.cpp` / `runtime_core.cpp`):**
   - Ensure keyboard input (`Enter` = START `0x1000`, `Z` = A `0x8000`, `X` = B `0x4000`, Arrow keys = Analog Stick) populates `OSContPad` (`0x800AB0A8`) and `gButtonsPressed` (`0x800E5DB2`) so menus and gameplay are controllable.

## Verification Loop
After each edit:
1. Kill any running `NX2E_Recomp.exe`.
2. Run `cmake --build "D:\Recompile Projects\Gex64_Recomp\build" --config Release`.
3. Launch `NX2E_Recomp.exe` with the ROM path for 4 seconds, then inspect `runtime_trace.log` for `[GFX_TASK]` and active game threads.
