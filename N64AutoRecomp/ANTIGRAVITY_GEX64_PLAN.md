# Goal: Render Gex 64 - Enter the Gecko via GLideN64.dll & Enable Playable Input

## Workspace & Build Paths
- **Runtime & Toolkit Repo:** `D:\Recompile Projects\N64AutoRecomp`
- **Recompiled Gex 64 Project:** `D:\Recompile Projects\Gex64_Recomp`
- **ROM File:** `D:\Recompile Projects\N64_ROMs\Gex 64 - Enter the Gecko (USA).n64`
- **32-bit Win32 Build Command (Required to match 32-bit `GLideN64.dll`):**
  `cmake --build "D:\Recompile Projects\Gex64_Recomp\build" --config Release`
- **Executable & Trace Output:**
  - `D:\Recompile Projects\Gex64_Recomp\build\Release\NX2E_Recomp.exe`
  - `D:\Recompile Projects\Gex64_Recomp\build\Release\runtime_trace.log`

## What Is Already Built & Verified
1. **32-bit `NX2E_Recomp.exe` + `GLideN64.dll` (`ZilmarGfxBridge`):**
   - `include/n64_runtime/zilmar_gfx.hpp` and `src/n64_runtime/zilmar_gfx.cpp` load Project64 3.0's 32-bit `GLideN64.dll`, pass `GFX_INFO`, and log `[GFX_PLUGIN] GLideN64.dll initialized & RomOpen() succeeded!`.
2. **Hardware Profile (`Project64.rdb` for `Gex 64 - Enter the Gecko (U)`):**
   - `osMemSize` (`0x80000318`) = `0x00400000` (4 MB RDRAM).
   - 32 KB virtual Controller Pak (`save_pak.cpp`) is wired to `osPfs*` hooks.
3. **Key Gex 64 Engine Addresses (`D:\Recompile Projects\Gex64_Recomp\src\boot_segment_00.cpp`):**
   - `0x80000400`: Boot entry point.
   - `0x8003b5f8` (prio 14): Engine supervisor thread.
   - `0x800354e0` (prio 12): `mainproc` (initializes controllers at `0x800aec20`/`0x800aec40`, streams level assets via PI DMA, and drives game states).
   - `0x8003b804`: Main 60Hz game logic loop.
   - `0x8003bb78`: Master 3D scene builder (enters 3D engine at `L_8003BC18` when `*(int32_t*)0x80154718 == 0` and `*(int32_t*)0x80070134 == 2`, submitting `OSTask` structs `type == 1` via `osSendMesg`).

## Exact Remaining Tasks for Antigravity
1. **Unblock `osRecvMesg` & `osStartThread` Frame Yielding (`src/n64_runtime/runtime_core.cpp` & `src/n64_runtime/os_scheduler.cpp`):**
   - Right now, `boot_and_run_entry()` calls `call_vaddr(cpu_, entry_point_)`, which enters `osStartThread` / `osRecvMesg`, where `mainproc` (`0x800354e0`) blocks on `0x800aec40` (`osContInit`) and `scheduler_.dispatch_next` spins without pumping Win32 events (`display_.pump_events()`), triggering `VI` (`4`), `SI` (`5`), `SP` (`9`), and `DP` (`14`) events, or calling `gliden64_.update_screen(fb_phys_)`.
   - Fix the scheduler yield loop so every yield pumps Win32 messages, fires hardware interrupts (`4, 5, 9, 14`), wakes game threads (`prio < 100`) waiting on `wait_mq`, and advances `mainproc` past `osContInit` (`0x800aec40`) into the 3D loop.
2. **Verify `GLideN64.dll` 3D Frame Rendering (`src/n64_runtime/zilmar_gfx.cpp` & `runtime_core.cpp`):**
   - Confirm `osSendMesg` intercepts graphics `OSTask` (`w0 == 1`, `data_ptr` at `+0x30`), logs `[GFX_TASK]`, copies the 64-byte `OSTask` into `SP_DMEM + 0x0FC0`, calls `gliden64_.process_dlist(&rdram_[msg_phys])`, and calls `gliden64_.update_screen(fb_phys_)` on every frame.
   - Verify whether `GLideN64.dll` expects `MemoryBswaped = FALSE` (current big-endian RDRAM) or `TRUE` (32-bit word-swapped RDRAM) so the Crystal Dynamics / Midway intro and 3D Title Screen render cleanly instead of a white/black screen.
3. **Verify Playable Controls (`src/n64_runtime/win32_display.cpp` & `runtime_core.cpp`):**
   - Map keyboard controls (`Enter` = START `0x1000`, `Z` = A `0x8000`, `X` = B `0x4000`, `C` = Z-Trigger `0x2000`, Arrow keys = Analog Stick) into `OSContPad` (`0x800AB0A8`) and `0x800E5DB0` so menus and Gex movement respond in real time.

## Automated Verification Loop (Run After Every Edit)
1. `Stop-Process -Name "NX2E_Recomp" -Force -ErrorAction SilentlyContinue`
2. `cmake --build "D:\Recompile Projects\Gex64_Recomp\build" --config Release`
3. Launch `NX2E_Recomp.exe` in `D:\Recompile Projects\Gex64_Recomp\build\Release` with `"D:\Recompile Projects\N64_ROMs\Gex 64 - Enter the Gecko (USA).n64"` for 4 seconds.
4. Check `runtime_trace.log` for `[GFX_PLUGIN]`, `[PI_DMA]`, and `[GFX_TASK]` until 3D display lists are actively being rendered by `GLideN64.dll`.
