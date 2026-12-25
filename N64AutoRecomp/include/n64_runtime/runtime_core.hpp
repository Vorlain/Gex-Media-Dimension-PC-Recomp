#pragma once

#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "n64_runtime/f3dex2_renderer.hpp"
#include "n64_runtime/n64_audio.hpp"
#include "n64_runtime/message_hub.hpp"
#include "n64_runtime/os_events.hpp"
#include "n64_runtime/os_scheduler.hpp"
#include "n64_runtime/save_pak.hpp"
#include "n64_runtime/cartridge_hub.hpp"
#include "n64_runtime/overlay_hub.hpp"
#include "n64_runtime/win32_display.hpp"

namespace n64_rt {

struct CpuContext {
    std::array<uint64_t, 32> r{};
    // VR4300 COP1 in N64 FR=0 mode: 32 x 32-bit FGRs where even reg 2k holds bits [31:0]
    // and odd reg 2k+1 holds bits [63:32] of a 64-bit double/long pair.
    std::array<uint32_t, 32> f{};
    uint64_t hi = 0;
    uint64_t lo = 0;
    uint32_t fcr31 = 0;
    bool cp1_cond = false;
    uint8_t* rdram = nullptr;

    inline uint32_t fpr_u32(uint8_t reg) const noexcept { return f[reg & 31u]; }
    inline void set_fpr_u32(uint8_t reg, uint32_t v) noexcept { f[reg & 31u] = v; }

    inline uint64_t fpr_u64(uint8_t reg) const noexcept {
        const uint8_t base = reg & 30u;
        return (static_cast<uint64_t>(f[base + 1u]) << 32) | static_cast<uint64_t>(f[base]);
    }
    inline void set_fpr_u64(uint8_t reg, uint64_t v) noexcept {
        const uint8_t base = reg & 30u;
        f[base]      = static_cast<uint32_t>(v);
        f[base + 1u] = static_cast<uint32_t>(v >> 32);
    }

    inline float fpr_f32(uint8_t reg) const noexcept { return std::bit_cast<float>(f[reg & 31u]); }
    inline void set_fpr_f32(uint8_t reg, float v) noexcept { f[reg & 31u] = std::bit_cast<uint32_t>(v); }

    inline double fpr_f64(uint8_t reg) const noexcept { return std::bit_cast<double>(fpr_u64(reg)); }
    inline void set_fpr_f64(uint8_t reg, double v) noexcept { set_fpr_u64(reg, std::bit_cast<uint64_t>(v)); }

    inline uint32_t cvt_w(double v) const noexcept {
        if (!std::isfinite(v) || v >= 2147483647.0) return 0x7FFFFFFFu;
        if (v <= -2147483648.0) return 0x80000000u;
        switch (fcr31 & 3u) {
            case 0: return static_cast<uint32_t>(static_cast<int32_t>(std::nearbyint(v)));
            case 1: return static_cast<uint32_t>(static_cast<int32_t>(v));
            case 2: return static_cast<uint32_t>(static_cast<int32_t>(std::ceil(v)));
            default: return static_cast<uint32_t>(static_cast<int32_t>(std::floor(v)));
        }
    }

    inline uint64_t cvt_l(double v) const noexcept {
        if (!std::isfinite(v) || v >= 9223372036854775807.0) return 0x7FFFFFFFFFFFFFFFull;
        if (v <= -9223372036854775808.0) return 0x8000000000000000ull;
        switch (fcr31 & 3u) {
            case 0: return static_cast<uint64_t>(static_cast<int64_t>(std::nearbyint(v)));
            case 1: return static_cast<uint64_t>(static_cast<int64_t>(v));
            case 2: return static_cast<uint64_t>(static_cast<int64_t>(std::ceil(v)));
            default: return static_cast<uint64_t>(static_cast<int64_t>(std::floor(v)));
        }
    }

    inline void eval_fpu_cond(double a, double b, uint8_t cond) noexcept {
        const bool unord = std::isnan(a) || std::isnan(b);
        const bool eq = !unord && (a == b);
        const bool lt = !unord && (a < b);
        cp1_cond = ((cond & 1u) && unord) || ((cond & 2u) && eq) || ((cond & 4u) && lt);
        if (cp1_cond) fcr31 |= (1u << 23);
        else fcr31 &= ~(1u << 23);
    }

    inline void dmultu(uint64_t a, uint64_t b) noexcept {
        const uint64_t a0 = uint32_t(a), a1 = a >> 32;
        const uint64_t b0 = uint32_t(b), b1 = b >> 32;
        const uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
        const uint64_t mid = (p00 >> 32) + uint32_t(p01) + uint32_t(p10);
        lo = (p00 & 0xFFFFFFFFull) | (mid << 32);
        hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    }

    inline void dmult(int64_t a, int64_t b) noexcept {
        const bool neg = (a < 0) != (b < 0);
        const uint64_t ua = (a < 0) ? (0ull - uint64_t(a)) : uint64_t(a);
        const uint64_t ub = (b < 0) ? (0ull - uint64_t(b)) : uint64_t(b);
        dmultu(ua, ub);
        if (neg) {
            lo = ~lo + 1ull;
            hi = ~hi + (lo == 0 ? 1ull : 0ull);
        }
    }
};

using RecompFunc = void(*)(CpuContext&);

struct DmaLogEntry {
    uint32_t rom_offset = 0;
    uint32_t rdram_vaddr = 0;
    uint32_t length = 0;
};

class RuntimeEnvironment {
public:
    static constexpr size_t kRdramSize = 8 * 1024 * 1024; // 8 MB RDRAM backing (4 MB active osMemSize for Gex 64)

    RuntimeEnvironment();

    bool load_rom(const std::filesystem::path& rom_path);
    void register_function_table(const std::unordered_map<uint32_t, RecompFunc>& table);
    void boot_and_run_entry();
    void run_frame_loop();
    void flush_pending_gfx();
    void flush_pending_audio();
    [[nodiscard]] bool has_pending_audio() const noexcept { return !pending_audio_tasks_.empty(); }

    // Hardware DMA & Memory helpers
    void pi_dma_read(uint32_t rom_offset, uint32_t rdram_vaddr, uint32_t length);
    uint32_t on_mmio_read32(uint32_t phys_addr);
    uint32_t on_cart_read32(uint32_t phys_addr);
    void on_mmio_write32(uint32_t phys_addr, uint32_t val);
    void call_vaddr(CpuContext& ctx, uint32_t vaddr);
    void interpret_vaddr(CpuContext& ctx, uint32_t vaddr);
    void handle_libultra_hook(CpuContext& ctx, const char* symbol_name, uint32_t vaddr);

    [[nodiscard]] CpuContext& cpu() noexcept { return cpu_; }
    [[nodiscard]] const std::vector<DmaLogEntry>& dma_log() const noexcept { return dma_log_; }
    [[nodiscard]] const std::vector<std::string>& trace_log() const noexcept { return trace_log_; }

    std::vector<std::string> trace_log_;
    void log_trace(std::string msg);
    bool abort_current_thread_ = false;
    bool trace_calls_ = false;
    bool post380_ = false;

    int swap_call_depth(int next_depth) noexcept {
        int prev = call_depth_;
        call_depth_ = next_depth;
        return prev;
    }
    bool swap_mainproc_loop(bool next_val) noexcept {
        bool prev = in_mainproc_loop_;
        in_mainproc_loop_ = next_val;
        return prev;
    }
    void set_current_thread_prio(int prio) noexcept { current_thread_prio_ = prio; }
    void yield_from_finished_fiber() { scheduler_.yield_current(); }
    void cooperative_yield();
    std::vector<uint32_t> call_stack_;
    struct OsTimerPending { uint32_t timer_vaddr = 0; uint32_t mq = 0; uint32_t msg = 0; uint64_t deadline = 0; uint64_t interval = 0; };
    std::vector<OsTimerPending> timers_;
    void process_timers();

    SavePakSystem& save_pak() { return save_pak_; }
    void pump_window_events(uint32_t vaddr = 0) {
        (void)vaddr;
        if (!display_.pump_events()) std::exit(0);
        process_display_hotkeys();
        save_pak_.select_bank(display_.poll_bank_switch(save_pak_.active_bank()));
    }
    void process_display_hotkeys();

    uint32_t read_cp0_count() const;

private:
    void sync_controller_ram();
    void process_pif_joybus(uint32_t pif_phys);
    void write_telemetry_js(uint32_t frame_num, uint16_t btns, int8_t sx, int8_t sy);
    void load_graphics_config();
    void save_graphics_config() const;
    void update_window_title();
    void present_swapped_framebuffer(uint32_t fb_phys);

    std::vector<uint8_t> rdram_;
    std::vector<uint8_t> rom_data_;
    CpuContext cpu_{};
    uint32_t entry_point_ = 0x80000400u;
    std::unordered_map<uint32_t, RecompFunc> func_table_;
    std::unordered_map<uint32_t, uint64_t> dyn_ovl_sig_; // 8-byte code fingerprint for dynamic overlays (>= 0x80100000)
    std::vector<DmaLogEntry> dma_log_;

    int call_depth_ = 0;
    bool in_mainproc_loop_ = false;
    int current_thread_prio_ = 0;
    std::chrono::steady_clock::time_point boot_time_;

    OsScheduler scheduler_;
    OsEventManager events_;
    MessageHub msg_hub_;
    Win32Display display_{640, 480};
    F3dex2Renderer renderer_;
    N64AudioSystem audio_;
    uint32_t rendered_fb_ = 0;
    uint64_t render_generation_ = 0;
    uint64_t presented_generation_ = 0;
    SavePakSystem save_pak_;

    uint32_t si_dram_addr_ = 0;
    uint32_t sp_mem_addr_ = 0;
    uint32_t sp_dram_addr_ = 0;
    uint32_t fb_phys_ = 0x00200000u;
    uint32_t pending_gfx_task_ = 0;
    struct PendingAudioTask {
        uint32_t dl_ptr = 0;
        uint32_t dl_size = 0;
        uint32_t done_mq = 0;
        uint32_t done_msg = 0;
    };
    std::vector<PendingAudioTask> pending_audio_tasks_;
    uint32_t vi_origin_phys_ = 0x00200000u;
    uint32_t vi_retrace_count_ = 1;
    uint32_t vi_retrace_accum_ = 0;
    uint32_t gfx_task_count_ = 0;
    std::string base_window_title_;
    CartridgeHub cart_hub_;
    OverlayHub ovl_hub_;

    // Cooperative game-side thread context switching (NBME) emulated with fibers.
    struct GameFiberRec { void* fiber = nullptr; bool started = false; bool alive = true; };
    std::unordered_map<uint32_t, GameFiberRec> game_thread_fibers_;
    std::unordered_map<uint32_t, void*> game_ctx_owner_;
    void* game_sched_fiber_ = nullptr;
    void* game_last_yield_ = nullptr;
    uint32_t game_resume_ctx_ = 0;
    bool game_on_sched_ = false;
    uint32_t game_current_ctx_addr_ = 0;
    struct GameFiberState { int call_depth = 0; std::vector<uint32_t> call_stack; bool in_mainproc_loop = false; };
    std::unordered_map<void*, GameFiberState> game_fiber_states_;
    void game_switch_fiber(void* next);
    void save_game_ctx(CpuContext& ctx, uint32_t ctx_addr);
    void load_game_ctx(CpuContext& ctx, uint32_t ctx_addr);
    void game_yield_switch(CpuContext& ctx);
    void game_restore_switch(CpuContext& ctx, uint32_t target_ctx);
    void* game_get_or_create_fiber(uint32_t ctx_addr);
    void game_sched_loop();
    static void __stdcall game_fiber_entry(void* param);
    static void __stdcall game_sched_entry(void* param);
};

RuntimeEnvironment& global_runtime();

} // namespace n64_rt




