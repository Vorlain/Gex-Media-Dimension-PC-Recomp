#pragma comment(lib, "opengl32.lib")
#include "n64_runtime/zilmar_gfx.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <windows.h>

namespace n64_rt {

namespace {
#pragma pack(push, 1)
struct ZilmarGfxInfo {
    HWND hWnd;
    HWND hStatusBar;
    BOOL MemoryBswaped;
    BYTE* HEADER;
    BYTE* RDRAM;
    BYTE* DMEM;
    BYTE* IMEM;
    uint32_t* MI_INTR_REG;
    uint32_t* DPC_START_REG;
    uint32_t* DPC_END_REG;
    uint32_t* DPC_CURRENT_REG;
    uint32_t* DPC_STATUS_REG;
    uint32_t* DPC_CLOCK_REG;
    uint32_t* DPC_BUFBUSY_REG;
    uint32_t* DPC_PIPEBUSY_REG;
    uint32_t* DPC_TMEM_REG;
    uint32_t* VI_STATUS_REG;
    uint32_t* VI_ORIGIN_REG;
    uint32_t* VI_WIDTH_REG;
    uint32_t* VI_INTR_REG;
    uint32_t* VI_V_CURRENT_LINE_REG;
    uint32_t* VI_TIMING_REG;
    uint32_t* VI_V_SYNC_REG;
    uint32_t* VI_H_SYNC_REG;
    uint32_t* VI_LEAP_REG;
    uint32_t* VI_H_START_REG;
    uint32_t* VI_V_START_REG;
    uint32_t* VI_V_BURST_REG;
    uint32_t* VI_X_SCALE_REG;
    uint32_t* VI_Y_SCALE_REG;
    void(__cdecl* CheckInterrupts)(void);
};
#pragma pack(pop)

using FnInitiateGFX = BOOL(__cdecl*)(ZilmarGfxInfo);
using FnReadScreen  = void(__cdecl*)(void** dest, long* width, long* height);

void __cdecl dummy_check_interrupts() {}
ZilmarGfxInfo g_info{};
FnReadScreen g_fn_read_screen = nullptr;
uint32_t g_present_count = 0;
HDC g_gl_hdc = nullptr;
HGLRC g_gl_hglrc = nullptr;

void dump_bmp_24(const char* path, const uint8_t* bgr, long w, long h) {
    if (!path || !bgr || w <= 0 || h <= 0) return;
    FILE* fp = nullptr;
    fopen_s(&fp, path, "wb");
    if (!fp) return;
    const uint32_t row_raw = uint32_t(w) * 3u;
    const uint32_t row_pad = (row_raw + 3u) & ~3u;
    const uint32_t img_sz  = row_pad * uint32_t(h);
    uint8_t hdr[54]{};
    hdr[0] = 'B'; hdr[1] = 'M';
    const uint32_t file_sz = 54u + img_sz;
    std::memcpy(&hdr[2], &file_sz, 4);
    const uint32_t off = 54u;
    std::memcpy(&hdr[10], &off, 4);
    const uint32_t dib_sz = 40u;
    std::memcpy(&hdr[14], &dib_sz, 4);
    std::memcpy(&hdr[18], &w, 4);
    std::memcpy(&hdr[22], &h, 4);
    const uint16_t planes = 1, bpp = 24;
    std::memcpy(&hdr[26], &planes, 2);
    std::memcpy(&hdr[28], &bpp, 2);
    std::memcpy(&hdr[34], &img_sz, 4);
    std::fwrite(hdr, 1, 54, fp);
    const uint8_t pad[3]{0, 0, 0};
    for (long y = 0; y < h; ++y) {
        std::fwrite(bgr + size_t(y) * row_raw, 1, row_raw, fp);
        if (row_pad > row_raw) std::fwrite(pad, 1, row_pad - row_raw, fp);
    }
    std::fclose(fp);
}

inline void bswap32_copy(uint8_t* dst, const uint8_t* src, size_t num_bytes) {
    const size_t words = num_bytes >> 2;
    const auto* s = reinterpret_cast<const uint32_t*>(src);
    auto* d = reinterpret_cast<uint32_t*>(dst);
    for (size_t i = 0; i < words; ++i) {
        d[i] = _byteswap_ulong(s[i]);
    }
}
} // namespace

void ZilmarGfxBridge::sync_rdram_swapped(const uint8_t* rdram, size_t rdram_size) {
    if (!rdram || rdram_size == 0) return;
    if (rdram_swapped_.size() < rdram_size) {
        rdram_swapped_.resize(rdram_size, 0);
    }
    bswap32_copy(rdram_swapped_.data(), rdram, rdram_size);
}

bool ZilmarGfxBridge::init(void* hwnd, uint8_t* rom_hdr, uint8_t* rdram, size_t rdram_size) {
    if (loaded_) return true;
    if (!hwnd || !rom_hdr || !rdram || rdram_size == 0) return false;

    HMODULE mod = LoadLibraryA("Jabo_Direct3D8.dll");
    if (!mod) return false;

    auto fn_initiate_gfx = reinterpret_cast<FnInitiateGFX>(GetProcAddress(mod, "InitiateGFX"));
    fn_rom_open_          = reinterpret_cast<FnVoid>(GetProcAddress(mod, "RomOpen"));
    fn_rom_closed_        = reinterpret_cast<FnVoid>(GetProcAddress(mod, "RomClosed"));
    fn_process_dlist_     = reinterpret_cast<FnVoid>(GetProcAddress(mod, "ProcessDList"));
    fn_update_screen_     = reinterpret_cast<FnVoid>(GetProcAddress(mod, "UpdateScreen"));
    fn_vi_status_changed_ = reinterpret_cast<FnVoid>(GetProcAddress(mod, "ViStatusChanged"));
    fn_vi_width_changed_  = reinterpret_cast<FnVoid>(GetProcAddress(mod, "ViWidthChanged"));
    g_fn_read_screen      = reinterpret_cast<FnReadScreen>(GetProcAddress(mod, "ReadScreen"));
    g_present_count       = 0;

    if (!fn_initiate_gfx || !fn_process_dlist_ || !fn_update_screen_) {
        FreeLibrary(mod);
        return false;
    }

    host_rdram_ = rdram;
    host_rdram_size_ = rdram_size;
    bswap32_copy(header_swapped_.data(), rom_hdr, 64);
    sync_rdram_swapped(rdram, rdram_size);

    // Standard NTSC 320x240 RGBA5551 VI register state
    vi_[0]  = 0x00003202u; // VI_STATUS_REG (16-bit RGBA5551)
    vi_[1]  = 0x00200000u; // VI_ORIGIN_REG (Gex 64 FB0 in 4MB RDRAM)
    vi_[2]  = 320u;        // VI_WIDTH_REG
    vi_[3]  = 2u;          // VI_INTR_REG
    vi_[4]  = 0u;          // VI_V_CURRENT_LINE_REG
    vi_[5]  = 0x03E52239u; // VI_TIMING_REG
    vi_[6]  = 0x0000020Du; // VI_V_SYNC_REG (525 lines)
    vi_[7]  = 0x00000C15u; // VI_H_SYNC_REG
    vi_[8]  = 0x0C150C15u; // VI_LEAP_REG
    vi_[9]  = 0x006C02ECu; // VI_H_START_REG
    vi_[10] = 0x002501FFu; // VI_V_START_REG
    vi_[11] = 0x000E0204u; // VI_V_BURST_REG
    vi_[12] = 0x00000200u; // VI_X_SCALE_REG (320)
    vi_[13] = 0x00000400u; // VI_Y_SCALE_REG (240)

    HWND parent = static_cast<HWND>(hwnd);

    std::memset(&g_info, 0, sizeof(g_info));
    g_info.hWnd = parent;
    g_info.hStatusBar = nullptr;
    g_info.MemoryBswaped = TRUE; // Project64 32-bit little-endian word order
    g_info.HEADER = header_swapped_.data();
    g_info.RDRAM = rdram_swapped_.data();
    g_info.DMEM = dmem_.data();
    g_info.IMEM = imem_.data();
    g_info.MI_INTR_REG = &mi_intr_;
    g_info.DPC_START_REG = &dpc_[0]; g_info.DPC_END_REG = &dpc_[1];
    g_info.DPC_CURRENT_REG = &dpc_[2]; g_info.DPC_STATUS_REG = &dpc_[3];
    g_info.DPC_CLOCK_REG = &dpc_[4]; g_info.DPC_BUFBUSY_REG = &dpc_[5];
    g_info.DPC_PIPEBUSY_REG = &dpc_[6]; g_info.DPC_TMEM_REG = &dpc_[7];
    g_info.VI_STATUS_REG = &vi_[0]; g_info.VI_ORIGIN_REG = &vi_[1];
    g_info.VI_WIDTH_REG = &vi_[2]; g_info.VI_INTR_REG = &vi_[3];
    g_info.VI_V_CURRENT_LINE_REG = &vi_[4]; g_info.VI_TIMING_REG = &vi_[5];
    g_info.VI_V_SYNC_REG = &vi_[6]; g_info.VI_H_SYNC_REG = &vi_[7];
    g_info.VI_LEAP_REG = &vi_[8]; g_info.VI_H_START_REG = &vi_[9];
    g_info.VI_V_START_REG = &vi_[10]; g_info.VI_V_BURST_REG = &vi_[11];
    g_info.VI_X_SCALE_REG = &vi_[12]; g_info.VI_Y_SCALE_REG = &vi_[13];
    g_info.CheckInterrupts = &dummy_check_interrupts;

    // Zilmar GFX 1.3 passes GFX_INFO by value on the stack
    if (!fn_initiate_gfx(g_info)) {
        FreeLibrary(mod);
        return false;
    }
    if (fn_rom_open_) fn_rom_open_();
    g_gl_hdc = wglGetCurrentDC();
    g_gl_hglrc = wglGetCurrentContext();
    using FnMoveScreen = void(__cdecl*)(int, int);
    auto fn_move_screen = reinterpret_cast<FnMoveScreen>(GetProcAddress(mod, "MoveScreen"));
    if (fn_move_screen) fn_move_screen(0, 0);
    if (fn_vi_status_changed_) fn_vi_status_changed_();
    if (fn_vi_width_changed_) fn_vi_width_changed_();

    dll_ = mod;
    loaded_ = true;
    return true;
}

void ZilmarGfxBridge::set_vi_reg(uint32_t idx, uint32_t val) {
    if (idx >= 14) return;
    const uint32_t prev = vi_[idx];
    vi_[idx] = val;
    if (!loaded_) return;
    if (idx == 0 && val != prev && fn_vi_status_changed_) fn_vi_status_changed_();
    if (idx == 2 && val != prev && fn_vi_width_changed_) fn_vi_width_changed_();
}

void ZilmarGfxBridge::process_dlist(const uint8_t* ostask64, const uint8_t* rdram, size_t rdram_size) {
    if (!loaded_ || !ostask64) return;
    const uint8_t* src_rdram = rdram ? rdram : host_rdram_;
    const size_t src_size = (rdram && rdram_size > 0) ? rdram_size : host_rdram_size_;
    sync_rdram_swapped(src_rdram, src_size);

    // Copy 64-byte OSTask into SP_DMEM + 0x0FC0 in 32-bit host-endian word order
    bswap32_copy(&dmem_[0x0FC0], ostask64, 64);
    uint32_t* dmem32 = reinterpret_cast<uint32_t*>(&dmem_[0x0FC0]);
    if (dmem32[5] == 0) dmem32[5] = 0x0800u;
    dmem32[10] = 0;
    dmem32[11] = 0;
    if (g_gl_hdc && g_gl_hglrc) wglMakeCurrent(g_gl_hdc, g_gl_hglrc);
    mi_intr_ |= 0x20u; // MI_INTR_DP
    fn_process_dlist_();
}

void ZilmarGfxBridge::update_screen(uint32_t fb_phys) {
    if (!loaded_) return;
    if (fb_phys != 0) vi_[1] = fb_phys;
    // Ensure VI registers are unblanked if a frame is being presented before next VBlank swap
    if ((vi_[0] & 0x3u) == 0) {
        vi_[0] = 0x00003202u;
        if (fn_vi_status_changed_) fn_vi_status_changed_();
    }
    if (vi_[2] == 0) {
        vi_[2] = 320u;
        if (fn_vi_width_changed_) fn_vi_width_changed_();
    }
    if (vi_[9] == 0)  vi_[9]  = 0x006C02ECu;
    if (vi_[10] == 0) vi_[10] = 0x002501FFu;
    if (vi_[12] == 0) vi_[12] = 0x00000200u;
    if (vi_[13] == 0) vi_[13] = 0x00000400u;
    if (g_gl_hdc && g_gl_hglrc) wglMakeCurrent(g_gl_hdc, g_gl_hglrc);
    vi_[4] = (g_present_count & 1u) ? 2u : 0u;
    fn_update_screen_();
    ++g_present_count;
    if (g_fn_read_screen && (g_present_count == 40 || g_present_count == 140 || g_present_count == 260 || g_present_count == 380)) {
        char dir_buf[512]{};
        if (GetEnvironmentVariableA("N64_SCREENSHOT_DIR", dir_buf, sizeof(dir_buf)) > 0) {
            void* pixels = nullptr;
            long w = 0, h = 0;
            g_fn_read_screen(&pixels, &w, &h);
            if (pixels && w > 0 && h > 0) {
                char out_path[600]{};
                std::snprintf(out_path, sizeof(out_path), "%s\\gliden64_f%u.bmp", dir_buf, g_present_count);
                dump_bmp_24(out_path, static_cast<const uint8_t*>(pixels), w, h);
            }
        }
    }
}

void ZilmarGfxBridge::shutdown() {
    if (!loaded_) return;
    if (fn_rom_closed_) fn_rom_closed_();
    if (dll_) FreeLibrary(static_cast<HMODULE>(dll_));
    dll_ = nullptr;
    loaded_ = false;
}

} // namespace n64_rt













