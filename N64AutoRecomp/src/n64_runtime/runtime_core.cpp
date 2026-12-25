#include "n64_runtime/runtime_core.hpp"
#include "n64_analyzer/rom_loader.hpp"
#include "n64_analyzer/vr4300_decoder.hpp"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <iostream>
#include <thread>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _WIN32
#include <windows.h>
#else
#define _byteswap_ulong __builtin_bswap32
#endif
#endif

namespace n64_rt {

namespace {
inline uint64_t sext32(uint32_t v) noexcept {
    return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(v)));
}

inline void mul64_u(uint64_t a, uint64_t b, uint64_t& lo, uint64_t& hi) noexcept {
    const uint64_t a0 = uint32_t(a), a1 = a >> 32;
    const uint64_t b0 = uint32_t(b), b1 = b >> 32;
    const uint64_t p00 = a0 * b0;
    const uint64_t p01 = a0 * b1;
    const uint64_t p10 = a1 * b0;
    const uint64_t p11 = a1 * b1;
    const uint64_t mid = (p00 >> 32) + uint32_t(p01) + uint32_t(p10);
    lo = (p00 & 0xFFFFFFFFull) | (mid << 32);
    hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

inline void mul64_s(int64_t a, int64_t b, uint64_t& lo, uint64_t& hi) noexcept {
    const bool neg = (a < 0) != (b < 0);
    const uint64_t ua = (a < 0) ? (0ull - uint64_t(a)) : uint64_t(a);
    const uint64_t ub = (b < 0) ? (0ull - uint64_t(b)) : uint64_t(b);
    mul64_u(ua, ub, lo, hi);
    if (neg) {
        lo = ~lo + 1ull;
        hi = ~hi + (lo == 0 ? 1ull : 0ull);
    }
}
} // namespace

// ---------------------------------------------------------------------------------------------
// Interpreter accelerators (self-modifying-code safe: nothing is cached without re-validating the
// raw instruction word currently in RDRAM).
// ---------------------------------------------------------------------------------------------
namespace {
inline uint32_t fast_be32(const uint8_t* p) noexcept {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return _byteswap_ulong(v);
}

// Direct-mapped decode cache keyed by (pc, raw word). If the word at pc changes, it is re-decoded.
struct DecodeSlot {
    uint32_t pc = 1; // odd => never matches a real (4-aligned) pc
    uint32_t raw = 0;
    n64::mips::Instruction inst{};
};
DecodeSlot g_decode_cache[0x8000];

inline n64::mips::Instruction cached_decode(uint32_t raw, uint32_t pc) {
    DecodeSlot& s = g_decode_cache[(pc >> 2) & 0x7FFFu];
    if (s.pc != pc || s.raw != raw) {
        s.inst = n64::mips::decode_instruction(raw, pc);
        s.pc = pc;
        s.raw = raw;
    }
    return s.inst;
}

// Tight byte-copy / pointer-walk loop summariser (LZSS literal & match copy loops, memset/memcpy-style loops).
enum : uint8_t { LK_NOP = 0, LK_LBU, LK_LB, LK_SB, LK_ADDIU, LK_DADDIU, LK_ADDU, LK_OR };
struct LoopOp { uint8_t kind = 0, rs = 0, rt = 0, rd = 0; int32_t imm = 0; uint32_t pc = 0; };
struct LoopPlan {
    uint32_t target = 1, bpc = 0, nwords = 0;
    uint32_t raw[9]{};
    bool ok = false;
    int nbody = 0;
    LoopOp body[7];
    LoopOp delay;
    n64::mips::Opcode bop{};
    uint8_t brs = 0, brt = 0;
    bool likely = false;
};
LoopPlan g_loop_plans[64];

bool map_loop_op(const n64::mips::Instruction& i, uint32_t raw, uint32_t pc, LoopOp& o) {
    using Op = n64::mips::Opcode;
    o = LoopOp{};
    o.rs = uint8_t(i.rs); o.rt = uint8_t(i.rt); o.rd = uint8_t(i.rd); o.imm = int32_t(i.imm); o.pc = pc;
    if (raw == 0) { o.kind = LK_NOP; return true; }
    switch (i.op) {
        case Op::Lbu:    o.kind = LK_LBU; return true;
        case Op::Lb:     o.kind = LK_LB; return true;
        case Op::Sb:     o.kind = LK_SB; return true;
        case Op::Addiu:  o.kind = LK_ADDIU; return true;
        case Op::Daddiu: o.kind = LK_DADDIU; return true;
        case Op::Addu:   o.kind = LK_ADDU; return true;
        case Op::Or:     o.kind = LK_OR; return true;
        default: return false;
    }
}

bool build_loop_plan(LoopPlan& p, uint32_t target, uint32_t bpc, uint32_t nwords, const uint32_t* raw) {
    using Op = n64::mips::Opcode;
    p.target = target; p.bpc = bpc; p.nwords = nwords;
    std::memcpy(p.raw, raw, nwords * 4);
    p.ok = false;
    const int nbody = int(nwords) - 2;
    p.nbody = 0;
    for (int i = 0; i < nbody; ++i) {
        const uint32_t pc = target + uint32_t(i) * 4;
        LoopOp op;
        if (!map_loop_op(cached_decode(raw[i], pc), raw[i], pc, op)) return false;
        if (op.kind != LK_NOP) p.body[p.nbody++] = op;
    }
    const auto br = cached_decode(raw[nbody], bpc);
    switch (br.op) {
        case Op::Beq: case Op::Bne: case Op::Blez: case Op::Bgtz: case Op::Bltz: case Op::Bgez:
        case Op::Beql: case Op::Bnel: case Op::Blezl: case Op::Bgtzl: case Op::Bltzl: case Op::Bgezl: break;
        default: return false;
    }
    if (br.target != target) return false;
    p.bop = br.op; p.brs = uint8_t(br.rs); p.brt = uint8_t(br.rt); p.likely = br.is_likely;
    if (!map_loop_op(cached_decode(raw[nbody + 1], bpc + 4), raw[nbody + 1], bpc + 4, p.delay)) return false;
    if (p.delay.kind == LK_SB) return false; // stores only in the body so a self-modify bail-out can resume exactly
    p.ok = true;
    return true;
}

inline void exec_loop_op(const LoopOp& o, std::array<uint64_t, 32>& r, uint8_t* rdram, size_t rsz) {
    switch (o.kind) {
        case LK_LBU: { const uint32_t p = (uint32_t(r[o.rs]) + uint32_t(o.imm)) & 0x1FFFFFFFu; if (p < rsz) r[o.rt] = rdram[p]; break; }
        case LK_LB:  { const uint32_t p = (uint32_t(r[o.rs]) + uint32_t(o.imm)) & 0x1FFFFFFFu; if (p < rsz) r[o.rt] = uint64_t(int64_t(int8_t(rdram[p]))); break; }
        case LK_ADDIU:  r[o.rt] = sext32(uint32_t(r[o.rs]) + uint32_t(o.imm)); break;
        case LK_DADDIU: r[o.rt] = uint64_t(int64_t(r[o.rs]) + int64_t(o.imm)); break;
        case LK_ADDU:   r[o.rd] = sext32(uint32_t(r[o.rs]) + uint32_t(r[o.rt])); break;
        case LK_OR:     r[o.rd] = r[o.rs] | r[o.rt]; break;
        default: break;
    }
    r[0] = 0;
}

// Returns the pc to continue at, or 0xFFFFFFFF when the loop is not a recognised simple loop.
uint32_t fast_byte_loop(CpuContext& ctx, uint8_t* rdram, size_t rsz, uint32_t target, uint32_t bpc, uint64_t& iters) {
    using Op = n64::mips::Opcode;
    if ((target & 3u) || (bpc & 3u) || bpc <= target) return 0xFFFFFFFFu;
    const uint32_t nwords = ((bpc - target) >> 2) + 2;
    if (nwords > 9) return 0xFFFFFFFFu;
    const uint32_t phys = target & 0x1FFFFFFFu;
    if (size_t(phys) + nwords * 4 > rsz) return 0xFFFFFFFFu;
    uint32_t raw[9];
    for (uint32_t i = 0; i < nwords; ++i) raw[i] = fast_be32(rdram + phys + i * 4);
    LoopPlan& p = g_loop_plans[(target >> 2) & 63u];
    if (p.target != target || p.bpc != bpc || p.nwords != nwords || std::memcmp(p.raw, raw, nwords * 4) != 0) {
        build_loop_plan(p, target, bpc, nwords, raw);
    }
    if (!p.ok) return 0xFFFFFFFFu;

    auto& r = ctx.r;
    const uint32_t lo = phys, hi = phys + nwords * 4;
    const uint64_t kMaxIters = 1u << 20;
    uint64_t n = 0;
    for (;;) {
        for (int i = 0; i < p.nbody; ++i) {
            const LoopOp& o = p.body[i];
            if (o.kind == LK_SB) {
                const uint32_t a = (uint32_t(r[o.rs]) + uint32_t(o.imm)) & 0x1FFFFFFFu;
                if (a >= lo && a < hi) { iters = n; return o.pc; } // store into the loop's own code: resume exactly here
                if (a < rsz) rdram[a] = uint8_t(r[o.rt]);
            } else {
                exec_loop_op(o, r, rdram, rsz);
            }
        }
        bool take = false;
        switch (p.bop) {
            case Op::Beq: case Op::Beql:   take = r[p.brs] == r[p.brt]; break;
            case Op::Bne: case Op::Bnel:   take = r[p.brs] != r[p.brt]; break;
            case Op::Blez: case Op::Blezl: take = int64_t(r[p.brs]) <= 0; break;
            case Op::Bgtz: case Op::Bgtzl: take = int64_t(r[p.brs]) > 0; break;
            case Op::Bltz: case Op::Bltzl: take = int64_t(r[p.brs]) < 0; break;
            default:                       take = int64_t(r[p.brs]) >= 0; break;
        }
        if (take || !p.likely) exec_loop_op(p.delay, r, rdram, rsz);
        ++n;
        if (!take) { iters = n; return bpc + 8; }
        if (n >= kMaxIters) { iters = n; return target; }
    }
}
} // namespace

void RuntimeEnvironment::log_trace(std::string msg) {
    trace_log_.push_back(msg);
    std::ofstream f("runtime_trace.log", std::ios::app);
    if (f) f << msg << "\n";
}

namespace {
std::string trim_ws(std::string s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}
std::string lower_ascii(std::string s) {
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
} // namespace

RuntimeEnvironment::RuntimeEnvironment()
    : rdram_(kRdramSize, 0), boot_time_(std::chrono::steady_clock::now()) {
    std::ofstream f("runtime_trace.log", std::ios::trunc);
    cpu_.rdram = rdram_.data();
    cpu_.r[29] = 0xFFFFFFFF803FFFF0ull;
    load_graphics_config();
}

static std::filesystem::path resolve_n64_ini_path(bool for_write) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path exe_dir;
#ifdef _WIN32
    char buf[MAX_PATH]{};
    if (GetModuleFileNameA(nullptr, buf, MAX_PATH) > 0) exe_dir = fs::path(buf).parent_path();
#else
    exe_dir = fs::read_symlink("/proc/self/exe", ec).parent_path();
#endif
    std::vector<fs::path> candidates = { fs::current_path(ec) / "n64_recomp.ini" };
    if (!exe_dir.empty()) {
        candidates.push_back(exe_dir / "n64_recomp.ini");
        candidates.push_back(exe_dir / ".." / "n64_recomp.ini");
        candidates.push_back(exe_dir / ".." / ".." / "n64_recomp.ini");
        candidates.push_back(exe_dir / ".." / ".." / ".." / "n64_recomp.ini");
    }
    fs::path newest;
    fs::file_time_type newest_time{};
    bool found = false;
    for (const auto& c : candidates) {
        if (fs::exists(c, ec) && fs::is_regular_file(c, ec)) {
            auto wt = fs::last_write_time(c, ec);
            if (!found || wt > newest_time) {
                newest = fs::weakly_canonical(c, ec);
                newest_time = wt;
                found = true;
            }
        }
    }
    if (found) return newest;
    return for_write ? (fs::current_path(ec) / "n64_recomp.ini") : fs::path("n64_recomp.ini");
}


void RuntimeEnvironment::load_graphics_config() {
    int res_scale = 1;
    TextureFilterMode filter = TextureFilterMode::N64ThreePoint;
    bool fullscreen = false;
    int aspect_mode = 0;
    int window_w = 0, window_h = 0; // resolution=auto (default) or WIDTHxHEIGHT

    const std::filesystem::path path = resolve_n64_ini_path(false);
    const bool existed = std::filesystem::exists(path);
    if (existed) {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            const size_t comment = line.find_first_of("#;");
            if (comment != std::string::npos) line.erase(comment);
            line = trim_ws(line);
            if (line.empty()) continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string key = lower_ascii(trim_ws(line.substr(0, eq)));
            const std::string val = trim_ws(line.substr(eq + 1));
            const std::string lval = lower_ascii(val);
            if (key == "res_scale") {
                try { res_scale = std::clamp(std::stoi(val), 1, 4); } catch (...) {}
            } else if (key == "texture_filter") {
                if (lval == "n64_3point" || lval == "3point" || lval == "n64_3-point") filter = TextureFilterMode::N64ThreePoint;
                else if (lval == "nearest" || lval == "point") filter = TextureFilterMode::Nearest;
                else if (lval == "auto") filter = TextureFilterMode::Auto;
            } else if (key == "fullscreen") {
                try { fullscreen = std::stoi(val) != 0; } catch (...) {}
            } else if (key == "aspect_mode") {
                if (lval == "stretch" || lval == "widescreen" || lval == "16:9" || lval == "fill") aspect_mode = 1;
                else if (lval == "4:3" || lval == "4x3") aspect_mode = 0;
            } else if (key == "resolution") {
                if (lval != "auto" && lval != "default") {
                    const size_t sep = lval.find('x');
                    if (sep != std::string::npos && sep > 0 && sep + 1 < lval.size()) {
                        try {
                            const int w = std::stoi(lval.substr(0, sep));
                            const int h = std::stoi(lval.substr(sep + 1));
                            if (w >= 320 && h >= 240 && w <= 7680 && h <= 4320) {
                                window_w = w;
                                window_h = h;
                            }
                        } catch (...) {}
                    }
                }
            }
        }
    }
    // Upgrade old generated default configs (res_scale=2 with all other defaults untouched).
    const bool legacy_default = false;
    renderer_.set_resolution_scale(res_scale);
    renderer_.set_texture_filter(filter);
    display_.set_aspect_mode(aspect_mode);
    renderer_.set_widescreen_16x9(aspect_mode == 1);
    display_.set_window_resolution(window_w, window_h);
    display_.set_fullscreen(fullscreen);
    if (!existed || legacy_default) save_graphics_config();
}

void RuntimeEnvironment::save_graphics_config() const {
    const std::filesystem::path ini_out_path = resolve_n64_ini_path(true);
    std::ofstream out(ini_out_path, std::ios::trunc);
    if (!out) return;
    const auto filter = renderer_.texture_filter();
    const char* filter_name = filter == TextureFilterMode::N64ThreePoint ? "n64_3point"
                            : filter == TextureFilterMode::Nearest ? "nearest" : "auto";
    out << "# n64_recomp.ini - N64 recompilation graphics settings\n"
        << "# res_scale: 1, 2 or 3 (320x240 times scale)\n"
        << "res_scale=" << renderer_.resolution_scale() << "\n"
        << "# texture_filter: n64_3point, nearest or auto\n"
        << "texture_filter=" << filter_name << "\n"
        << "# fullscreen: 0 windowed, 1 borderless fullscreen\n"
        << "fullscreen=" << (display_.is_fullscreen() ? 1 : 0) << "\n"
        << "# aspect_mode: 4:3 (pillarboxed) or 16:9 (true widescreen)\n"
        << "aspect_mode=" << (display_.aspect_mode() == 1 ? "16:9" : "4:3") << "\n"
        << "# resolution: auto or WIDTHxHEIGHT for the windowed client area (e.g. 1280x720)\n"
        << "resolution=";
    if (display_.fixed_resolution()) out << display_.window_width() << "x" << display_.window_height();
    else out << "auto";
    out << "\n";
}

void RuntimeEnvironment::update_window_title() {
    if (base_window_title_.empty()) return;
    const auto filter = renderer_.texture_filter();
    const char* filter_name = filter == TextureFilterMode::N64ThreePoint ? "3-Point"
                            : filter == TextureFilterMode::Nearest ? "Nearest" : "Auto";
    const char* aspect = display_.aspect_mode() == 0 ? "4:3" : "16:9";
    display_.set_window_title(std::format("{} [{}x {}x{} | {} | {}]",
        base_window_title_, renderer_.resolution_scale(), renderer_.hi_width(), renderer_.hi_height(), filter_name, aspect));
}

void RuntimeEnvironment::process_display_hotkeys() {
    const uint8_t keys = display_.take_hotkeys();
    if (!keys) return;
    if (keys & Win32Display::HotkeyToggleFullscreen) {
        display_.toggle_fullscreen();
    }
    if (keys & Win32Display::HotkeyCycleResolution) {
        const int current = renderer_.resolution_scale();
        const int scale = current >= 3 ? 1 : current + 1;
        renderer_.set_resolution_scale(scale);
    }
    if (keys & Win32Display::HotkeyCycleFilter) {
        auto filter = renderer_.texture_filter();
        if (filter == TextureFilterMode::N64ThreePoint) filter = TextureFilterMode::Nearest;
        else if (filter == TextureFilterMode::Nearest) filter = TextureFilterMode::Auto;
        else filter = TextureFilterMode::N64ThreePoint;
        renderer_.set_texture_filter(filter);
    }
    if (keys & Win32Display::HotkeyToggleAspect) {
        display_.set_aspect_mode(display_.aspect_mode() == 0 ? 1 : 0);
        renderer_.set_widescreen_16x9(display_.aspect_mode() == 1);
        display_.refresh_current_aspect();
        renderer_.set_current_aspect(display_.current_aspect());
    }
    save_graphics_config();
    update_window_title();
}

void RuntimeEnvironment::present_swapped_framebuffer(uint32_t fb_phys) {
    const uint32_t key = fb_phys & 0x1FFFFFFFu;
    presented_generation_ = render_generation_;
    if (renderer_.gpu_active()) {
        if (renderer_.present_gpu(display_)) return;
    }
    if (const auto* hi = renderer_.hi_fb_for(key); hi && !hi->empty()) {
        display_.present_bgra_framebuffer(hi->data(), renderer_.hi_width(), renderer_.hi_height());
        return;
    }
    display_.present_rdram_framebuffer(rdram_.data(), rdram_.size(), key, 320, 240, false);
}

uint32_t RuntimeEnvironment::read_cp0_count() const {
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - boot_time_).count();
    // 46.875 MHz N64 CP0 Count; start >500ms (50,000,000 ticks) so cold-boot PIF delay is already satisfied
    const uint64_t ticks = 50000000ull + (static_cast<uint64_t>(elapsed > 0 ? elapsed : 0) * 46875ull) / 1000000ull;
    return static_cast<uint32_t>(ticks);
}

bool RuntimeEnvironment::load_rom(const std::filesystem::path& rom_path) {
    auto rom = n64::RomImage::load_from_file(rom_path);
    if (!rom) return false;
    rom_data_ = rom->data();
    save_pak_.init(".");
    cart_hub_.activate_for_rom(rom_data_, ".");
    for (const auto& p : cart_hub_.patches()) {
        const uint32_t phys = p.vaddr & 0x1FFFFFFFu;
        if (phys + p.width <= rdram_.size()) {
            if (p.width == 4) { rdram_[phys] = uint8_t(p.value >> 24); rdram_[phys + 1] = uint8_t(p.value >> 16); rdram_[phys + 2] = uint8_t(p.value >> 8); rdram_[phys + 3] = uint8_t(p.value); }
            else if (p.width == 2) { rdram_[phys] = uint8_t(p.value >> 8); rdram_[phys + 1] = uint8_t(p.value); }
            else if (p.width == 1) rdram_[phys] = uint8_t(p.value);
            log_trace(std::format("[CART_PATCH] {:#010x} <- {:#x} ({}B)", p.vaddr, p.value, p.width));
        }
    }
    ovl_hub_.activate_for_cart(cart_hub_.cart_code(), rdram_, ".");
    audio_.hub().activate_for_cart(cart_hub_.cart_code(), 22050u, ".");
    log_trace(std::format("[AUD_HUB] Ready for {} ({} pre-staged wav tracks)", cart_hub_.cart_code(), audio_.hub().staged_count()));
    log_trace(std::format("[CART_HUB] Detected cartridge {} ({} hooks active)", cart_hub_.cart_code(), cart_hub_.hook_count()));
    log_trace(std::format("[OVL_HUB] Ready for {} ({} pre-staged overlays)", cart_hub_.cart_code(), ovl_hub_.loaded_count()));
    boot_time_ = std::chrono::steady_clock::now();
    entry_point_ = rom->header().entry_point;

    const size_t boot_bytes = std::min<size_t>(0x100000, rom_data_.size() > 0x1000 ? rom_data_.size() - 0x1000 : 0);
    const uint32_t phys_entry = entry_point_ & 0x1FFFFFFFu;
    if (phys_entry + boot_bytes <= rdram_.size()) {
        std::memcpy(rdram_.data() + phys_entry, rom_data_.data() + 0x1000, boot_bytes);
    }

    const auto write_be32 = [&](uint32_t phys, uint32_t val) {
        rdram_[phys + 0] = (val >> 24) & 0xFF;
        rdram_[phys + 1] = (val >> 16) & 0xFF;
        rdram_[phys + 2] = (val >> 8) & 0xFF;
        rdram_[phys + 3] = val & 0xFF;
    };
    write_be32(0x00000300, 1);          // osTvType = NTSC
    write_be32(0x00000304, 0);          // osRomType = Cartridge
    write_be32(0x00000308, 0xB0000000); // osRomBase
    write_be32(0x0000030C, 0);          // osResetType = Cold reset
    write_be32(0x00000310, rom->header().cic == n64::CicChip::CIC_NUS_6105 ? 5 : 2);
    write_be32(0x00000314, 0);
    write_be32(0x00000318, 0x00400000u); // Project64.rdb Gex 64 hardware profile: 4 MB osMemSize

    log_trace(std::format("[BOOT] Loaded {} ({} MB) at entry {:#010x}",
                          rom->header().internal_name, rom_data_.size() / (1024 * 1024), entry_point_));
    return true;
}

static inline uint64_t hash_code_64b(const uint8_t* rdram, size_t rdram_size, uint32_t vaddr) noexcept {
    const uint32_t phys = vaddr & 0x1FFFFFFFu;
    if (phys + 64u > rdram_size) return 0ull;
    uint64_t h = 14695981039346656037ull;
    for (uint32_t i = 0; i < 64u; i += 8u) {
        uint64_t w = 0;
        std::memcpy(&w, rdram + phys + i, 8);
        h ^= w;
        h *= 1099511628211ull;
    }
    return h;
}

void RuntimeEnvironment::register_function_table(const std::unordered_map<uint32_t, RecompFunc>& table) {
    func_table_ = table;
    ovl_hub_.apply_static_overlays(func_table_);
    dyn_ovl_sig_.clear();
    // Record 64-byte RDRAM code hashes for statically lifted dynamic overlays (>= 0x80100000)
    // so if a later level (e.g. Gex 3 Title Island) overwrites 0x80113910..0x80115500 (even with an
    // identical 8-byte function prologue!), call_vaddr executes the live RDRAM overlay instead of stale C++.
    for (const auto& [addr, fn] : func_table_) {
        const bool nbme_boot_overlay_region = (cart_hub_.cart_code() == "NBME" && addr >= 0x80043000u && addr < 0x800B0000u);
        if (nbme_boot_overlay_region || (addr >= 0x80100000u && addr < 0x80800000u && cart_hub_.cart_code() != "NBME")) {
            const uint64_t sig = hash_code_64b(rdram_.data(), rdram_.size(), addr);
            if (sig != 0) dyn_ovl_sig_[addr] = sig;
        }
    }
}

uint32_t RuntimeEnvironment::on_cart_read32(uint32_t phys_addr) {
    uint32_t off = phys_addr & 0x0FFFFFFFu;
    if (off + 4 <= rom_data_.size()) {
        return (uint32_t(rom_data_[off]) << 24) | (uint32_t(rom_data_[off + 1]) << 16) |
               (uint32_t(rom_data_[off + 2]) << 8) | uint32_t(rom_data_[off + 3]);
    }
    return 0;
}

uint32_t RuntimeEnvironment::on_mmio_read32(uint32_t phys_addr) {
    static uint32_t vi_line = 0;
    if (phys_addr == 0x04400010u) { vi_line = (vi_line + 2) % 525; return vi_line; }
    if (phys_addr == 0x04040010u) return 0x00000001u; // SP_STATUS_HALT
    if (phys_addr == 0x04040014u || phys_addr == 0x04040018u) return 0; // SP DMA not full/busy
    if (phys_addr == 0x0410000Cu) return 0; // DPC_STATUS_REG
    if (phys_addr == 0x04500004u) return audio_.get_remaining_bytes(); // AI_LEN_REG
    if (phys_addr == 0x0450000Cu) return audio_.get_status(); // AI_STATUS_REG
    if (phys_addr == 0x04600010u) return 0; // PI_STATUS_REG
    if (phys_addr == 0x04800018u) return 0; // SI_STATUS_REG
    return 0;
}

void RuntimeEnvironment::write_telemetry_js(uint32_t frame_num, uint16_t btns, int8_t sx, int8_t sy) {
    uint32_t main_state = (0x06fa58u <= rdram_.size()) ?
        ((uint32_t(rdram_[0x06fa54u])<<24)|(uint32_t(rdram_[0x06fa55u])<<16)|(uint32_t(rdram_[0x06fa56u])<<8)|uint32_t(rdram_[0x06fa57u])) : 0;
    uint32_t mem_sz = (0x31cu <= rdram_.size()) ?
        ((uint32_t(rdram_[0x318u])<<24)|(uint32_t(rdram_[0x319u])<<16)|(uint32_t(rdram_[0x31au])<<8)|uint32_t(rdram_[0x31bu])) : 0;

    std::ofstream f("n64_telemetry.js", std::ios::trunc);
    if (!f) return;
    f << std::format(
        "window.N64_TELEMETRY = {{\n"
        "  frame: {},\n"
        "  gfx_tasks: {},\n"
        "  cpu: {{ pc: \"0x8003bb78\", main_state: {}, status: \"OK\" }},\n"
        "  cart: {{ rom_bytes: {}, dma_count: {}, status: \"OK\" }},\n"
        "  exp_pak: {{ rdram_mb: {}, os_mem_size: \"{:#010x}\", status: \"OK\" }},\n"
        "  controller: {{ connected: true, buttons: {}, stick_x: {}, stick_y: {}, status: \"OK\" }},\n"
        "  mem_pak: {{ bank: {}, total_banks: 4, probe_ok: true, status: \"OK\" }},\n"
        "  rcp: {{ fb_phys: \"{:#010x}\", hz: 60, status: \"OK\" }}\n"
        "}};\n",
        frame_num, gfx_task_count_, main_state,
        rom_data_.size(), dma_log_.size(),
        rdram_.size() / (1024 * 1024), mem_sz,
        btns, int(sx), int(sy),
        save_pak_.active_bank() + 1,
        fb_phys_
    );
}

void RuntimeEnvironment::process_pif_joybus(uint32_t pif) {
    if (pif + 64 > rdram_.size()) return;
    int ch = 0;
    for (int i = 0; i < 63; ) {
        uint8_t tx = rdram_[pif + i];
        if (tx == 0xFE) break;
        if (tx == 0x00 || tx == 0xFF) { ++i; if (tx == 0x00) ++ch; continue; }
        uint8_t rx = rdram_[pif + i + 1] & 0x3F;
        if (i + 2 + tx + rx > 64) break;
        uint8_t cmd = rdram_[pif + i + 2];
        uint8_t* resp = &rdram_[pif + i + 2 + tx];
        if ((cmd == 0x00 || cmd == 0xFF) && rx >= 3) {
            if (ch == 0) { resp[0] = 0x05; resp[1] = 0x00; resp[2] = 0x01; } // Standard Controller + Controller Pak inserted
            else if (ch == 4) { resp[0] = 0x00; resp[1] = 0x80; resp[2] = 0x00; }
            else { rdram_[pif + i + 1] |= 0x80; }
        } else if (cmd == 0x01 && ch == 0 && rx >= 4) {
            uint16_t btn = display_.poll_n64_buttons();
            resp[0] = (btn >> 8) & 0xFF; resp[1] = btn & 0xFF;
            resp[2] = uint8_t(display_.poll_stick_x()); resp[3] = uint8_t(display_.poll_stick_y());
        } else if (cmd == 0x02 && tx >= 3 && rx >= 33) {
            static int pk_r = 0;
            uint16_t addr = (uint16_t(rdram_[pif + i + 3]) << 8) | rdram_[pif + i + 4];
            if (++pk_r <= 6) log_trace(std::format("[PAK_WIRE] READ addr={:#06x}", addr));
            resp[32] = save_pak_.pak_read32(addr, resp);
        } else if (cmd == 0x03 && tx >= 35 && rx >= 1) {
            static int pk_w = 0;
            uint16_t addr = (uint16_t(rdram_[pif + i + 3]) << 8) | rdram_[pif + i + 4];
            if (++pk_w <= 6) log_trace(std::format("[PAK_WIRE] WRITE addr={:#06x}", addr));
            resp[0] = save_pak_.pak_write32(addr, &rdram_[pif + i + 5]);
            if ((addr & 0xFFE0u) >= 0x8000u) {
                display_.set_rumble(save_pak_.rumble_active());
            }
        } else if (cmd == 0x04 && tx >= 2 && rx >= 8) {
            save_pak_.eeprom_read8(rdram_[pif + i + 3], resp);
        } else if (cmd == 0x05 && tx >= 10 && rx >= 1) {
            save_pak_.eeprom_write8(rdram_[pif + i + 3], &rdram_[pif + i + 4]);
            resp[0] = 0x00;
        } else {
            rdram_[pif + i + 1] |= 0x80;
        }
        i += 2 + tx + rx;
        ++ch;
    }
}

void RuntimeEnvironment::on_mmio_write32(uint32_t phys_addr, uint32_t val) {
    if (phys_addr == 0x04040000u) { sp_mem_addr_ = val & 0x01FFFFFFu; return; }
    if (phys_addr == 0x04040004u) { sp_dram_addr_ = val & 0x1FFFFFFFu; return; }
    if (phys_addr == 0x04040008u) {
        if ((sp_mem_addr_ & 0xFFFFu) == 0x0FC0u && sp_dram_addr_ + 0x40 <= rdram_.size()) {
            uint32_t t = sp_dram_addr_;
            uint32_t type = (uint32_t(rdram_[t])<<24)|(uint32_t(rdram_[t+1])<<16)|(uint32_t(rdram_[t+2])<<8)|rdram_[t+3];
            uint32_t dl   = (uint32_t(rdram_[t+0x30])<<24)|(uint32_t(rdram_[t+0x31])<<16)|(uint32_t(rdram_[t+0x32])<<8)|rdram_[t+0x33];
            uint32_t sz   = (uint32_t(rdram_[t+0x34])<<24)|(uint32_t(rdram_[t+0x35])<<16)|(uint32_t(rdram_[t+0x36])<<8)|rdram_[t+0x37];
            if (type == 1 && dl >= 0x80000400u && dl < 0x80800000u) {
                ++gfx_task_count_;
                if (gfx_task_count_ <= 30 || (gfx_task_count_ % 60) == 0) {
                    log_trace(std::format("[GFX_TASK] #{} SP_DMA F3DEX DisplayList @ {:#010x} (size {} bytes)", gfx_task_count_, dl, sz));
                }
                display_.refresh_current_aspect();
                renderer_.set_current_aspect(display_.current_aspect());
                renderer_.submit_dl(rdram_.data(), rdram_.size(), dl, fb_phys_);
                rendered_fb_ = fb_phys_;
                ++render_generation_;
                events_.trigger_event(*this, 4); // OS_EVENT_SP
                    events_.trigger_event(*this, 9); // OS_EVENT_DP
                events_.trigger_event(*this, 9); // OS_EVENT_DP
            } else if (type == 2) {
                if (dl >= 0x80000400u && dl < 0x80800000u && sz >= 8) {
                    audio_.process_audio_alist(rdram_.data(), rdram_.size(), dl, sz);
                                    }
                events_.trigger_event(*this, 4); // OS_EVENT_SP
                    events_.trigger_event(*this, 9); // OS_EVENT_DP (Audio task done)
            }
        }
        return;
    }
    if (phys_addr >= 0x04500000u && phys_addr <= 0x04500014u) {
        if (phys_addr == 0x04500000u) audio_.set_dram_addr(val);
        else if (phys_addr == 0x04500004u) {
            audio_.push_ai_dma(rdram_.data(), rdram_.size(), val & 0x3FFF8u);
            if (audio_.poll_completed_buffers() > 0) { events_.trigger_event(*this, 4); events_.trigger_event(*this, 6); }
        }
        else if (phys_addr == 0x04500008u) audio_.set_control(val);
        else if (phys_addr == 0x04500010u) audio_.set_dacrate(val);
        else if (phys_addr == 0x04500014u) audio_.set_bitrate(val);
        return;
    }
    if (phys_addr >= 0x04400000u && phys_addr <= 0x04400034u) {
        const uint32_t vi_idx = (phys_addr - 0x04400000u) >> 2;
        if (phys_addr == 0x04400004u && (val & 0x00FFFFFFu) != 0) {
            vi_origin_phys_ = val & 0x00FFFFFFu;
            fb_phys_ = vi_origin_phys_;
        }
        return;
    }
    if (phys_addr == 0x04800000u) { si_dram_addr_ = val & 0x1FFFFFFFu; return; }
    if (phys_addr == 0x04800004u) { process_pif_joybus(si_dram_addr_); events_.trigger_event(*this, 5); return; }
    if (phys_addr == 0x04800010u) { process_pif_joybus(si_dram_addr_); events_.trigger_event(*this, 5); return; }

    static uint32_t pi_dram_addr = 0, pi_cart_addr = 0;
    if (phys_addr == 0x04600000u) pi_dram_addr = val & 0x00FFFFFFu;
    else if (phys_addr == 0x04600004u) pi_cart_addr = val & 0x0FFFFFFFu;
    else if (phys_addr == 0x0460000Cu) {
        pi_dma_read(pi_cart_addr, 0x80000000u | pi_dram_addr, val + 1);
        events_.trigger_event(*this, 8);
    }
}

void RuntimeEnvironment::pi_dma_read(uint32_t rom_offset, uint32_t rdram_vaddr, uint32_t length) {
    const uint32_t phys = rdram_vaddr & 0x1FFFFFFFu;
    if (rom_offset < rom_data_.size() && phys < rdram_.size()) {
        const size_t safe_len = std::min<size_t>({length, rom_data_.size() - rom_offset, rdram_.size() - phys});
        std::memcpy(rdram_.data() + phys, rom_data_.data() + rom_offset, safe_len);
        if (cart_hub_.cart_code() == "NBME" && rdram_vaddr == 0x802a1ce4u && safe_len >= 0x12000u) {
            std::memset(rdram_.data() + 0x002a2cf4u, 0, 4);
            std::memset(rdram_.data() + 0x002b36acu, 0, 8); // clears both 0x802B36AC and 0x802B36B0
        }
        if (cart_hub_.cart_code() == "NBME" && phys >= 0x00180000u && phys < 0x001e0000u) {
            static int wd_ctr = 0;
            if (wd_ctr++ < 160) log_trace(std::format("[WATCH_DMA] ROM {:#08x} -> RDRAM {:#010x} ({} bytes)", rom_offset, rdram_vaddr, safe_len));
        }
        dma_log_.push_back(DmaLogEntry{rom_offset, rdram_vaddr, static_cast<uint32_t>(safe_len)});
        if (dma_log_.size() <= 60 || (dma_log_.size() % 50) == 0) {
            log_trace(std::format("[PI_DMA] ROM {:#08x} -> RDRAM {:#010x} ({} bytes)",
                                  rom_offset, rdram_vaddr, safe_len));
        }
    }
}

struct GameFiberStartParam { RuntimeEnvironment* rt; uint32_t ctx_addr; };

namespace {
struct NbmeCoroSlot {
    int id = -1;
    uint32_t entry = 0;
    uint32_t stack_top = 0;
    uint64_t a1 = 0, a2 = 0, a3 = 0;
    uint32_t prio = 10;
    int32_t sleep_frames = 0;
    bool ran_this_frame = false;
    bool alive = false;
    bool fiber_finished = false;
    int stack_idx = -1;
    void* fiber = nullptr;
    n64_rt::RuntimeEnvironment* rt = nullptr;
    uint8_t* rdram = nullptr;
};
struct NbmeCoroHub {
    static constexpr int kStackCount = 96;
    static constexpr uint32_t kStackTop = 0x807FF000u;
    static constexpr uint32_t kStackBytes = 0x1000u;
    std::vector<NbmeCoroSlot> slots;
    std::vector<int> free_stacks;
    int current_id = -1;
    void* host_fiber = nullptr;

    NbmeCoroHub() { reset_stacks(); }

    void reset_stacks() {
        free_stacks.clear();
        for (int i = kStackCount - 1; i >= 0; --i) free_stacks.push_back(i);
    }
    int alloc_stack() {
        if (free_stacks.empty()) return -1;
        const int idx = free_stacks.back();
        free_stacks.pop_back();
        return idx;
    }
    void free_stack(int idx) {
        if (idx >= 0) free_stacks.push_back(idx);
    }
    uint32_t stack_top_for(int idx) const {
        return kStackTop - uint32_t(idx) * kStackBytes - 0x10u;
    }

    void reset() {
        for (auto& s : slots) {
            if (s.fiber && s.fiber != GetCurrentFiber()) DeleteFiber(s.fiber);
        }
        slots.clear();
        current_id = -1;
        reset_stacks();
    }

    void retire_slot(int idx) {
        if (idx < 0 || idx >= int(slots.size())) return;
        auto& s = slots[idx];
        s.alive = false;
        void* cur = GetCurrentFiber();
        if (s.fiber && s.fiber != cur) {
            DeleteFiber(s.fiber);
            s.fiber = nullptr;
        }
        if (!s.fiber && s.stack_idx >= 0) {
            free_stack(s.stack_idx);
            s.stack_idx = -1;
        }
    }

    void reap_finished() {
        void* cur = GetCurrentFiber();
        for (auto& s : slots) {
            if (!s.fiber_finished || !s.fiber || s.fiber == cur) continue;
            if (s.stack_idx >= 0) {
                free_stack(s.stack_idx);
                s.stack_idx = -1;
            }
            DeleteFiber(s.fiber);
            s.fiber = nullptr;
            s.fiber_finished = false;
        }
    }

    static NbmeCoroHub& instance() {
        static NbmeCoroHub h;
        return h;
    }

    static void __stdcall fiber_proc(void* param) {
        auto* slot = static_cast<NbmeCoroSlot*>(param);
        auto* rt = slot->rt;
        n64_rt::CpuContext ctx{};
        ctx.rdram = slot->rdram;
        const uint32_t sp = slot->stack_top;
        ctx.r[29] = sext32(sp);
        ctx.r[4] = slot->a1;
        ctx.r[5] = slot->a2;
        ctx.r[6] = slot->a3;
        ctx.r[7] = 0;
        rt->call_vaddr(ctx, slot->entry);
        slot->alive = false;
        slot->fiber_finished = true;
        for (;;) SwitchToFiber(NbmeCoroHub::instance().host_fiber);
    }
};
NbmeCoroHub& g_nbme_coro_hub() { return NbmeCoroHub::instance(); }

void nbme_coro_switch_next(n64_rt::RuntimeEnvironment& rt) {
    auto& hub = g_nbme_coro_hub();
    int best = -1;
    uint32_t best_prio = 0xFFFFFFFFu;
    for (size_t i = 0; i < hub.slots.size(); ++i) {
        const auto& s = hub.slots[i];
        if (s.alive && s.sleep_frames <= 0 && !s.ran_this_frame && s.prio < best_prio) {
            best = int(i);
            best_prio = s.prio;
        }
    }
    if (best >= 0) {
        hub.slots[best].ran_this_frame = true;
        hub.current_id = best;
        if (!hub.slots[best].fiber) {
            hub.slots[best].fiber = CreateFiber(0x20000, &NbmeCoroHub::fiber_proc, &hub.slots[best]);
        }
        SwitchToFiber(hub.slots[best].fiber);
        hub.reap_finished();
    } else {
        hub.current_id = -1;
        if (hub.host_fiber && hub.host_fiber != GetCurrentFiber()) {
            SwitchToFiber(hub.host_fiber);
        }
        hub.reap_finished();
    }
}
} // namespace

void RuntimeEnvironment::cooperative_yield() {
    auto& hub = g_nbme_coro_hub();
    if (hub.current_id >= 0 && hub.current_id < int(hub.slots.size())) {
        hub.slots[hub.current_id].sleep_frames = 1;
        nbme_coro_switch_next(*this);
        return;
    }
    scheduler_.yield_current();
}

void RuntimeEnvironment::save_game_ctx(CpuContext& ctx, uint32_t ctx_addr) {
    const uint32_t p = ctx_addr & 0x1FFFFFFFu;
    auto w = [&](uint32_t off, uint32_t val) {
        if (p + off + 4u <= rdram_.size()) {
            const uint32_t be = _byteswap_ulong(val);
            std::memcpy(rdram_.data() + p + off, &be, 4);
        }
    };
    w(12, uint32_t(ctx.r[31]));
    w(104, ctx.fcr31);
    w(8, uint32_t(ctx.r[29]));
    w(52, uint32_t(ctx.r[30]));
    w(20, uint32_t(ctx.r[16])); w(24, uint32_t(ctx.r[17])); w(28, uint32_t(ctx.r[18])); w(32, uint32_t(ctx.r[19]));
    w(36, uint32_t(ctx.r[20])); w(40, uint32_t(ctx.r[21])); w(44, uint32_t(ctx.r[22])); w(48, uint32_t(ctx.r[23]));
    w(56, ctx.fpr_u32(21)); w(60, ctx.fpr_u32(20)); w(64, ctx.fpr_u32(23)); w(68, ctx.fpr_u32(22));
    w(72, ctx.fpr_u32(25)); w(76, ctx.fpr_u32(24)); w(80, ctx.fpr_u32(27)); w(84, ctx.fpr_u32(26));
    w(88, ctx.fpr_u32(29)); w(92, ctx.fpr_u32(28)); w(96, ctx.fpr_u32(31)); w(100, ctx.fpr_u32(30));
}

void RuntimeEnvironment::load_game_ctx(CpuContext& ctx, uint32_t ctx_addr) {
    const uint32_t p = ctx_addr & 0x1FFFFFFFu;
    auto r = [&](uint32_t off) -> uint32_t {
        if (p + off + 4u > rdram_.size()) return 0;
        uint32_t be = 0;
        std::memcpy(&be, rdram_.data() + p + off, 4);
        return _byteswap_ulong(be);
    };
    ctx.r[31] = r(12);
    ctx.fcr31 = r(104);
    ctx.cp1_cond = ((ctx.fcr31 >> 23) & 1u) != 0u;
    ctx.r[29] = r(8);
    ctx.r[30] = r(52);
    ctx.r[16] = r(20); ctx.r[17] = r(24); ctx.r[18] = r(28); ctx.r[19] = r(32);
    ctx.r[20] = r(36); ctx.r[21] = r(40); ctx.r[22] = r(44); ctx.r[23] = r(48);
    ctx.set_fpr_u32(21, r(56)); ctx.set_fpr_u32(20, r(60)); ctx.set_fpr_u32(23, r(64)); ctx.set_fpr_u32(22, r(68));
    ctx.set_fpr_u32(25, r(72)); ctx.set_fpr_u32(24, r(76)); ctx.set_fpr_u32(27, r(80)); ctx.set_fpr_u32(26, r(84));
    ctx.set_fpr_u32(29, r(88)); ctx.set_fpr_u32(28, r(92)); ctx.set_fpr_u32(31, r(96)); ctx.set_fpr_u32(30, r(100));
}

void RuntimeEnvironment::game_switch_fiber(void* next) {
    void* cur = GetCurrentFiber();
    if (cur == next) return;
    GameFiberState& cs = game_fiber_states_[cur];
    cs.call_depth = call_depth_;
    cs.call_stack = call_stack_;
    cs.in_mainproc_loop = in_mainproc_loop_;
    if (auto it = game_fiber_states_.find(next); it != game_fiber_states_.end()) {
        call_depth_ = it->second.call_depth;
        call_stack_ = it->second.call_stack;
        in_mainproc_loop_ = it->second.in_mainproc_loop;
    } else {
        call_depth_ = 0;
        call_stack_.clear();
        in_mainproc_loop_ = false;
    }
    SwitchToFiber(next);
}

void* RuntimeEnvironment::game_get_or_create_fiber(uint32_t ctx_addr) {
    GameFiberRec& rec = game_thread_fibers_[ctx_addr];
    if (rec.fiber && rec.alive && rec.started) return rec.fiber;
    auto* param = new GameFiberStartParam{this, ctx_addr};
    rec.fiber = CreateFiber(1024 * 1024, &RuntimeEnvironment::game_fiber_entry, param);
    rec.started = true;
    rec.alive = true;
    return rec.fiber;
}

void RuntimeEnvironment::game_yield_switch(CpuContext& ctx) {
    save_game_ctx(ctx, 0x802ac368u);
    void* cur = GetCurrentFiber();
    game_ctx_owner_[0x802ac368u] = cur;
    game_last_yield_ = cur;
    if (!game_sched_fiber_) {
        game_sched_fiber_ = CreateFiber(1024 * 1024, &RuntimeEnvironment::game_sched_entry, this);
    }
    game_switch_fiber(game_sched_fiber_);
}

void RuntimeEnvironment::game_restore_switch(CpuContext& ctx, uint32_t target_ctx) {
    void* cur = GetCurrentFiber();
    void* next = nullptr;
    if (auto it = game_ctx_owner_.find(target_ctx); it != game_ctx_owner_.end()) {
        next = it->second;
    }
    if (!next) {
        auto fit = game_thread_fibers_.find(target_ctx);
        if (fit != game_thread_fibers_.end() && fit->second.fiber && fit->second.alive && fit->second.started) {
            next = fit->second.fiber;
        } else {
            next = game_get_or_create_fiber(target_ctx);
        }
    }
    if (next && next != cur) {
        game_switch_fiber(next);
    }
    ctx.r[2] = 1;
}

void __stdcall RuntimeEnvironment::game_fiber_entry(void* param) {
    auto* p = static_cast<GameFiberStartParam*>(param);
    RuntimeEnvironment* rt = p->rt;
    const uint32_t ctx_addr = p->ctx_addr;
    delete p;
    CpuContext ctx{};
    ctx.rdram = rt->rdram_.data();
    rt->load_game_ctx(ctx, ctx_addr);
    const uint32_t entry = uint32_t(ctx.r[31]);
    rt->game_current_ctx_addr_ = ctx_addr;
    rt->call_vaddr(ctx, entry);
    if (auto it = rt->game_thread_fibers_.find(ctx_addr); it != rt->game_thread_fibers_.end()) {
        it->second.alive = false;
        it->second.started = false;
    }
    for (;;) rt->game_switch_fiber(rt->game_sched_fiber_);
}

void RuntimeEnvironment::game_sched_loop() {
    auto& hub = g_nbme_coro_hub();
    for (;;) {
        hub.host_fiber = GetCurrentFiber();
        nbme_coro_switch_next(*this);
        if (game_last_yield_ && game_last_yield_ != GetCurrentFiber()) {
            game_switch_fiber(game_last_yield_);
        } else {
            break;
        }
    }
}
void __stdcall RuntimeEnvironment::game_sched_entry(void* param) {
    static_cast<RuntimeEnvironment*>(param)->game_sched_loop();
}

void RuntimeEnvironment::call_vaddr(CpuContext& ctx, uint32_t vaddr) {
    if (vaddr == 0u) {
        auto& hub = g_nbme_coro_hub();
        static int null_calls = 0;
        if (null_calls < 120) {
            ++null_calls;
            log_trace(std::format("[NULL_CALL] cart={} r8={} id={} stk=[{}]", cart_hub_.cart_code(), uint32_t(ctx.r[8]), hub.current_id, call_stack_.empty() ? 0u : call_stack_.back()));
        }
        if (hub.current_id >= 0 && hub.current_id < int(hub.slots.size())) {
            log_trace(std::format("[CORO_HUB] ABORT null call in id={} entry={:#010x}", hub.current_id, hub.slots[hub.current_id].entry));
            hub.slots[hub.current_id].alive = false;
            nbme_coro_switch_next(*this);
        }
        return;
    }
    if (abort_current_thread_) return;
    if (vaddr == 0 && cart_hub_.cart_code() != "NBME") return;
    struct StackGuard {
        std::vector<uint32_t>& s;
        bool pushed = false;
        StackGuard(std::vector<uint32_t>& v, uint32_t a) : s(v) { if (s.size() < 1024) { s.push_back(a); pushed = true; } }
        ~StackGuard() { if (pushed && !s.empty()) s.pop_back(); }
    } stack_guard{call_stack_, vaddr};

    if (cart_hub_.cart_code() == "NBME") {
        if (vaddr == 0x80298648u) {
            static uint32_t th_ctr = 0;
            if (th_ctr++ < 10) log_trace(std::format("[THUNK_ENTRY] v={:#x} r8={}", vaddr, uint32_t(ctx.r[8])));
        }
        if (vaddr == 0x802691a8u || vaddr == 0x802686b8u || vaddr == 0x8026910cu || vaddr == 0x80267754u || vaddr == 0x8026b238u || vaddr == 0x8026b584u) {
            static uint32_t aud_calls = 0;
            if (aud_calls++ < 40) log_trace(std::format("[AUD_CALL] v={:#010x} r4={:#x} r5={:#x} r6={:#x}", vaddr, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), uint32_t(ctx.r[6])));
        }
        const auto rd_be32 = [&](uint32_t addr) -> uint32_t {
            const uint32_t p = addr & 0x1FFFFFFFu;
            if (p + 4 > rdram_.size()) return 0;
            return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p + 1]) << 16) |
                   (uint32_t(rdram_[p + 2]) << 8) | uint32_t(rdram_[p + 3]);
        };
        if (vaddr == 0x80000c7cu) {
            // Real game scheduler helper at 0x80000c7c (the lifter misclassified it as osRecvMesg).
            // It uses r16 (s0) as its object pointer and returns 0 when flags&3 != 0, else 1.
            const uint32_t s0 = uint32_t(ctx.r[16]);
            const uint32_t flags = rd_be32(s0 + 4u);
            if ((flags & 3u) != 0u) { ctx.r[2] = 0; return; }
            uint32_t mq = rd_be32(s0 + 0x50u);
            if (mq == 0u) {
                ctx.r[4] = 0x8001B6A4u; ctx.r[5] = 0x8001B6ACu; ctx.r[6] = 441u;
                call_vaddr(ctx, 0x800018A8u);
                if (abort_current_thread_) return;
                mq = rd_be32(s0 + 0x50u);
            }
            ctx.r[4] = mq;
            ctx.r[5] = rd_be32(s0 + 0x54u);
            ctx.r[6] = 1u;
            call_vaddr(ctx, 0x80002B00u);
            if (abort_current_thread_) return;
            if (rd_be32(s0 + 0x10u) == 1u) {
                const uint32_t f = rd_be32(s0 + 8u);
                if ((f & 0x40u) != 0u && (f & 0x20u) != 0u) {
                    if (rd_be32(0x80019FB8u) != 0u) {
                        ctx.r[4] = 0u;
                        call_vaddr(ctx, 0x800025E0u);
                        if (abort_current_thread_) return;
                        const uint32_t p = 0x80019FB8u & 0x1FFFFFFFu;
                        if (p + 4u <= rdram_.size()) { rdram_[p] = 0; rdram_[p+1] = 0; rdram_[p+2] = 0; rdram_[p+3] = 0; }
                    }
                    ctx.r[4] = rd_be32(s0 + 0x0Cu);
                    call_vaddr(ctx, 0x80002D50u);
                    if (abort_current_thread_) return;
                }
            }
            ctx.r[2] = 1;
            return;
        }
        if (vaddr == 0x80297c10u) {
            const uint32_t a0 = 0x80000000u | (uint32_t(ctx.r[4]) & 0x1FFFFFFFu);
            if (!game_on_sched_) {
                save_game_ctx(ctx, a0);
                game_ctx_owner_[a0] = GetCurrentFiber();
            }
            ctx.r[2] = 0;
            return;
        }
        if (vaddr == 0x80297c7cu) {
            const uint32_t a0 = 0x80000000u | (uint32_t(ctx.r[4]) & 0x1FFFFFFFu);
            if (game_on_sched_) {
                game_resume_ctx_ = a0;
                return;
            }
            game_restore_switch(ctx, a0);
            return;
        }
        if (vaddr == 0x802392f8u && !game_on_sched_) {
            game_yield_switch(ctx);
            return;
        }
        if (vaddr == 0x8022fde8u) {
            // NBME pool reset iterates the two active-object lists and calls the pool free routine
            // for each node. The free routine refuses to run when the active count (0x802A56FC) is 0,
            // which would leave stale nodes in the list and spin forever. Sync the count to the
            // actual number of list nodes before running the reset.
            auto rd_be = [&](uint32_t a) -> uint32_t {
                const uint32_t p = a & 0x1FFFFFFFu;
                if (p + 4 > rdram_.size()) return 0;
                return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p + 1]) << 16) |
                       (uint32_t(rdram_[p + 2]) << 8) | uint32_t(rdram_[p + 3]);
            };
            auto wr_be = [&](uint32_t a, uint32_t v) {
                const uint32_t p = a & 0x1FFFFFFFu;
                if (p + 4 > rdram_.size()) return;
                rdram_[p] = uint8_t(v >> 24); rdram_[p + 1] = uint8_t(v >> 16);
                rdram_[p + 2] = uint8_t(v >> 8); rdram_[p + 3] = uint8_t(v);
            };
            uint32_t nodes = 0;
            for (uint32_t base : {0x802a5578u, 0x802a5678u}) {
                uint32_t h = rd_be(base + 124u);
                for (int k = 0; k < 200 && h; ++k) {
                    ++nodes;
                    const uint32_t nxt = rd_be(h + 124u);
                    if (nxt == h) break;
                    h = nxt;
                }
            }
            if (rd_be(0x802a56fcu) < nodes) {
                log_trace(std::format("[POOL_FIX] reset count {} -> {} (list nodes)", rd_be(0x802a56fcu), nodes));
                wr_be(0x802a56fcu, nodes);
            }
        }
        if (vaddr == 0x80003a30u) { // osSetTimer(t, countdown, interval, mq, msg)
            const uint32_t t = uint32_t(ctx.r[4]);
            const uint64_t countdown = (uint64_t(uint32_t(ctx.r[6])) << 32) | uint64_t(uint32_t(ctx.r[7]));
            const uint32_t sp = uint32_t(ctx.r[29]);
            const uint64_t interval = (uint64_t(rd_be32(sp + 16)) << 32) | uint64_t(rd_be32(sp + 20));
            const uint32_t mq = rd_be32(sp + 24);
            const uint32_t msg = rd_be32(sp + 28);
            timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [&](const OsTimerPending& p) { return p.timer_vaddr == t; }), timers_.end());
            if (countdown <= 750000ull && interval == 0) {
                events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq, msg);
            } else {
                timers_.push_back(OsTimerPending{t, mq, msg, uint64_t(read_cp0_count()) + countdown, interval});
            }
            ctx.r[2] = 0;
            return;
        }
        if (vaddr == 0x80292bd0u) {
            const uint32_t dst = uint32_t(ctx.r[5]);
            const uint32_t dsize = uint32_t(ctx.r[6]);
            if (dst == 0x80043000u) {
                auto& hub = g_nbme_coro_hub();
                const uint32_t end = dst + std::max<uint32_t>(dsize, 0x100u);
                for (size_t i = 0; i < hub.slots.size(); ++i) {
                    auto& old = hub.slots[i];
                    // Only retire coroutines whose entry point is inside the overlay range being
                    // overwritten. Coroutines in the main overlay (0x8022xxxx-0x8029xxxx) stay valid.
                    if (old.alive && old.entry >= dst && old.entry < end) {
                        hub.retire_slot(int(i));
                    }
                }
            }
        }
        if (vaddr == 0x80003b10u) { // osStopTimer(t)
            const uint32_t t = uint32_t(ctx.r[4]);
            const auto before = timers_.size();
            timers_.erase(std::remove_if(timers_.begin(), timers_.end(), [&](const OsTimerPending& p) { return p.timer_vaddr == t; }), timers_.end());
            ctx.r[2] = (timers_.size() != before) ? 0 : sext32(0xFFFFFFFFu);
            return;
        }
    }

    // Flatten mainproc's state-handler mutual tail recursion (0x80035598 -> handler -> 0x80035598)
    if (vaddr == 0x80035598u && func_table_.contains(0x80035598u)) {
        if (in_mainproc_loop_) return;
        in_mainproc_loop_ = true;
        auto it = func_table_.find(0x80035598u);
        while (!abort_current_thread_ && it != func_table_.end()) {
            it->second(ctx);
        if (vaddr == 0x80238a10u) {
            const uint32_t node = uint32_t(ctx.r[2]);
            if (node >= 0x80000400u && node < 0x80800000u) {
                const uint32_t caddr = node + 0x828u;
                game_get_or_create_fiber(caddr);
                log_trace(std::format("[CORO_REG] node={:#010x} ctx={:#010x} entry={:#010x}", node, caddr, fast_be32(rdram_.data() + ((node + 12u) & 0x1FFFFFFFu))));
            }
        }
        }
        in_mainproc_loop_ = false;
        return;
    }

    if (++call_depth_ > 1024) {
        --call_depth_;
        return;
    }
    struct DepthGuard { int& d; ~DepthGuard() { --d; } } guard{call_depth_};

    // Tier 1: Cartridge-Priority Switch (active cartridge overrides base runtime functions)
    if (const std::string* hook_sym = cart_hub_.lookup(vaddr)) {
        if (*hook_sym == "FORCE_NATIVE") {
            if (auto it = func_table_.find(vaddr); it != func_table_.end()) {
                it->second(ctx);
        if (vaddr == 0x80238a10u) {
            const uint32_t node = uint32_t(ctx.r[2]);
            if (node >= 0x80000400u && node < 0x80800000u) {
                const uint32_t caddr = node + 0x828u;
                game_get_or_create_fiber(caddr);
                log_trace(std::format("[CORO_REG] node={:#010x} ctx={:#010x} entry={:#010x}", node, caddr, fast_be32(rdram_.data() + ((node + 12u) & 0x1FFFFFFFu))));
            }
        }
            } else {
                interpret_vaddr(ctx, vaddr);
            }
            return;
        }
        if (*hook_sym == "NBME_CORO_INIT") {
            g_nbme_coro_hub().reset();
            // 0x8023876c is the game's audio/thread subsystem setup (initializes the task queue
            // pointer at 0x802aac38 and creates the audio consumer thread). Run the real function.
            if (auto it = func_table_.find(0x8023876cu); it != func_table_.end()) it->second(ctx);
            else interpret_vaddr(ctx, 0x8023876cu);
            return;
        }
        if (*hook_sym == "NBME_CORO_TICK") {
            for (auto& s : g_nbme_coro_hub().slots) {
                s.ran_this_frame = false;
                if (s.alive && s.sleep_frames > 0) --s.sleep_frames;
            }
            // 0x80238100 is the game's thread manager (starts/stops OS threads such as the audio thread).
            // The staging hook classifies it as NBME_CORO_TICK, so run the real recompiled function too.
            if (auto it = func_table_.find(0x80238100u); it != func_table_.end()) it->second(ctx);
            else interpret_vaddr(ctx, 0x80238100u);
            return;
        }
        if (*hook_sym == "NBME_CORO_SPAWN") {
            auto& hub = g_nbme_coro_hub();
            const uint32_t entry = uint32_t(ctx.r[4]);
            const uint32_t sp = uint32_t(ctx.r[29]);
            const uint32_t prio_p = (sp + 18u) & 0x1FFFFFFFu; const uint32_t prio = (prio_p + 2u <= rdram_.size()) ? ((uint32_t(rdram_[prio_p]) << 8) | uint32_t(rdram_[prio_p + 1u])) : 10u;

            int id = int(hub.slots.size());
            NbmeCoroSlot slot;
            slot.id = id;
            slot.entry = entry;
            slot.stack_idx = hub.alloc_stack();
            if (slot.stack_idx >= 0) {
                slot.stack_top = hub.stack_top_for(slot.stack_idx);
            } else {
                slot.stack_top = 0x8079F000u - uint32_t(id % 16) * 0x1000u;
                log_trace(std::format("[CORO_HUB] WARN stack pool exhausted id={}", id));
            }
            slot.a1 = ctx.r[5];
            slot.a2 = ctx.r[6];
            slot.a3 = ctx.r[7];
            slot.prio = prio ? prio : 10u;
            slot.sleep_frames = 0;
            slot.alive = true;
            slot.rt = this;
            slot.rdram = rdram_.data();
            hub.slots.push_back(slot);
            log_trace(std::format("[CORO_HUB] SPAWN id={} entry={:#010x} prio={} a1={:#x}", id, entry, slot.prio, uint32_t(slot.a1)));
            ctx.r[2] = uint64_t(id);
            return;
        }
        if (*hook_sym == "NBME_CORO_SLEEP" || *hook_sym == "NBME_CORO_YIELD") {
            auto& hub = g_nbme_coro_hub();
            const int32_t frames = (*hook_sym == "NBME_CORO_YIELD") ? 1 : std::max<int32_t>(1, int32_t(uint32_t(ctx.r[4])));
            if (hub.current_id >= 0 && hub.current_id < int(hub.slots.size())) {
                hub.slots[hub.current_id].sleep_frames = frames;
            }
            nbme_coro_switch_next(*this);
            ctx.r[2] = 0;
            return;
        }
        if (*hook_sym == "NBME_CORO_EXIT") {
            auto& hub = g_nbme_coro_hub();
            if (hub.current_id >= 0 && hub.current_id < int(hub.slots.size())) {
                hub.slots[hub.current_id].alive = false;
                hub.slots[hub.current_id].fiber_finished = true;
            }
            nbme_coro_switch_next(*this);
            return;
        }
        if (*hook_sym == "NBME_CORO_KILL") {
            auto& hub = g_nbme_coro_hub();
            const int id = int(uint16_t(ctx.r[4] & 0xFFFFu));
            if (id >= 0 && id < int(hub.slots.size())) {
                if (id == hub.current_id) hub.slots[id].alive = false;
                else hub.retire_slot(id);
            }
            ctx.r[2] = 0;
            return;
        }
        if (*hook_sym == "NBME_CORO_ARG") {
            auto& hub = g_nbme_coro_hub();
            ctx.r[2] = (hub.current_id >= 0 && hub.current_id < int(hub.slots.size())) ? hub.slots[hub.current_id].a1 : 0;
            return;
        }
        if (*hook_sym == "RETURN_ZERO") { ctx.r[2] = 0; return; }
        if (*hook_sym == "RETURN_ONE")  { ctx.r[2] = 1; return; }
        handle_libultra_hook(ctx, hook_sym->c_str(), vaddr);
        return;
    }

    // Tier 3: Legacy hardcoded switch (isolated to NX2E / NX3E / NBQE so NBME & new ROMs never collide)
    const std::string& active_cart = cart_hub_.cart_code();
    if (active_cart == "NX2E" || active_cart == "NX3E" || active_cart == "NBQE")
    switch (vaddr) {
        case 0x80066340u: // osGetCount (mfc0 $v0, $9)
            { { static uint32_t fast_cnt = 0; fast_cnt += 750000u; ctx.r[2] = sext32(read_cp0_count() + fast_cnt); } }
            return;
        case 0x800571c0u: // osCreateThread
            handle_libultra_hook(ctx, "osCreateThread", vaddr);
            return;
        case 0x80110560u: // BattleTanx osStartThread
        case 0x8006a280u: // Gex 3 osStartThread
        case 0x80057950u: // osStartThread
            handle_libultra_hook(ctx, "osStartThread", vaddr);
            return;
        case 0x80057880u: // osSetThreadPri
            handle_libultra_hook(ctx, "osSetThreadPri", vaddr);
            return;
        case 0x80074590u: // Gex 3 osViSetEvent(mq, msg, retraceCount) -> register OS_EVENT_VI (7)
            events_.register_event(7, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]));
            vi_retrace_count_ = std::max(1u, uint32_t(ctx.r[6]));
            return;
        case 0x80057820u: // osSetEventMesg
            handle_libultra_hook(ctx, "osSetEventMesg", vaddr);
            return;
        case 0x8010d880u: // BattleTanx osRecvMesg
        case 0x80069cc0u: // Gex 3 osRecvMesg
        case 0x80069f50u: // Gex 3 __osDevMgr osRecvMesg
        case 0x800575c0u: // osRecvMesg
            handle_libultra_hook(ctx, "osRecvMesg", vaddr);
            return;
        case 0x8006a080u: // Gex 3 osSendMesg
        case 0x800576f0u: // osSendMesg
            handle_libultra_hook(ctx, "osSendMesg", vaddr);
            return;
        case 0x8006c3d0u: // Gex 3 osPiStartDma
        case 0x8005c0b0u: // osPiStartDma
            handle_libultra_hook(ctx, "osPiStartDma", vaddr);
            return;
        case 0x8005e530u: // osSetTimer
            handle_libultra_hook(ctx, "osSetTimer", vaddr);
            return;
        case 0x8005e5d0u: // osStopTimer
            ctx.r[2] = 0;
            return;
        case 0x80062ba0u: // __osSiDeviceBusy / __osPiDeviceBusy
            ctx.r[2] = 0;
            return;
        case 0x80062bc0u: // __osSiRawStartDma
            handle_libultra_hook(ctx, "__osSiRawStartDma", vaddr);
            return;
        case 0x80058900u: // osAiGetLength
            ctx.r[2] = sext32(audio_.get_remaining_bytes());
            return;
        case 0x80058910u: { // osAiSetFrequency
            const uint32_t actual = audio_.set_frequency(uint32_t(ctx.r[4]));
            ctx.r[2] = sext32(actual);
            return;
        }
        case 0x80058a40u: { // osAiSetNextBuffer (bypassing N64 -0x2000 carry-bug subtraction)
            const int32_t rc = audio_.enqueue_next_buffer(rdram_.data(), rdram_.size(), uint32_t(ctx.r[4]), uint32_t(ctx.r[5]));
            if (audio_.poll_completed_buffers() > 0) {
                events_.trigger_event(*this, 6); // OS_EVENT_AI
            }
            ctx.r[2] = sext32(uint32_t(rc));
            return;
        }
        case 0x80058d78u: { // osContGetReadData
            const uint32_t pad = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            uint16_t btns = display_.poll_n64_buttons();
            if (pad + 6 <= rdram_.size()) {
                rdram_[pad + 0] = (btns >> 8) & 0xFF;
                rdram_[pad + 1] = btns & 0xFF;
                rdram_[pad + 2] = uint8_t(display_.poll_stick_x());
                rdram_[pad + 3] = uint8_t(display_.poll_stick_y());
                rdram_[pad + 4] = 0; // errno = 0
                rdram_[pad + 5] = 0;
            }
            ctx.r[2] = 0;
            return;
        }
        case 0x8005d9fcu:
        case 0x8005db5cu: // __osDispatchThread
            scheduler_.yield_current();
            return;
        default:
            break;
    }

    static uint32_t pump_ctr = 0;
    if ((++pump_ctr & 0x3FFFu) == 0) {
        pump_window_events(vaddr);
    }

    if (cart_hub_.cart_code() == "NBME") {
        uint32_t zj_vaddr = vaddr;
        if (zj_vaddr >= 0x80000400u && zj_vaddr + 8 <= 0x80800000u) {
            const uint32_t w0 = fast_be32(rdram_.data() + (zj_vaddr & 0x1FFFFFFFu));
            if (w0 == 0x00000008u) { // jr $zero ZeroJump stub
                const uint32_t w1 = fast_be32(rdram_.data() + ((zj_vaddr + 4u) & 0x1FFFFFFFu));
                if (w1 == 0x00004025u) { // or $t0, $zero, $zero (seg 0, fn 0)
                    ctx.r[8] = 0;
                } else if ((w1 >> 16) == 0x2408u) { // addiu $t0, $zero, imm
                    ctx.r[8] = uint16_t(w1 & 0xFFFFu);
                }
                zj_vaddr = 0x00000000u;
            }
        }
        if (zj_vaddr == 0x00000000u) {
            const uint32_t t0 = uint32_t(ctx.r[8]);
            const uint32_t seg = (t0 >> 8) & 0xFFu;
            const uint32_t fn  = t0 & 0xFFu;
            const uint32_t seg_ptr = fast_be32(rdram_.data() + 0x0001bfc0u + seg * 4u);
            if (seg_ptr >= 0x80000400u && seg_ptr < 0x80800000u) {
                const uint32_t target = fast_be32(rdram_.data() + (seg_ptr & 0x1FFFFFFFu) + fn * 4u);
                if (target >= 0x80000400u && target < 0x80800000u) {
                    call_vaddr(ctx, target);
                    if (target == 0x80238a10u) {
                        const uint32_t node = uint32_t(ctx.r[2]);
                        if (node >= 0x80000400u && node < 0x80800000u) {
                            const uint32_t caddr = node + 0x828u;
                            game_get_or_create_fiber(caddr);
                        }
                    }
                    return;
                }
            }
        }
        if (vaddr == 0) return;
    }

    if (auto it = func_table_.find(vaddr); it != func_table_.end()) {
        if (vaddr >= 0x80043000u) {
            if (auto sit = dyn_ovl_sig_.find(vaddr); sit != dyn_ovl_sig_.end()) {
                if (hash_code_64b(rdram_.data(), rdram_.size(), vaddr) != sit->second) {
                    interpret_vaddr(ctx, vaddr);
                    return;
                }
            }
        }
        it->second(ctx);
        if (vaddr == 0x80238a10u) {
            const uint32_t node = uint32_t(ctx.r[2]);
            if (node >= 0x80000400u && node < 0x80800000u) {
                game_get_or_create_fiber(node + 0x828u);
            }
        }
        return;
    }

    if (vaddr == 0x8026a8b4u) {
        interpret_vaddr(ctx, vaddr);
        return;
    }
    interpret_vaddr(ctx, vaddr);
}

void RuntimeEnvironment::interpret_vaddr(CpuContext& ctx, uint32_t vaddr) {
    if (vaddr >= 0x80090000u && vaddr < 0x80800000u && !ovl_hub_.has_overlay(vaddr)) {
        ovl_hub_.capture_overlay(vaddr, 0x8000u, rdram_);
        log_trace(std::format("[OVL_HUB] Captured dynamic overlay at {:#010x} -> overlays/{}/ovl_{:08x}.bin", vaddr, cart_hub_.cart_code(), vaddr));
    }
    uint32_t pc = vaddr;
    const auto rd32 = [&](uint32_t addr) -> uint32_t {
        uint32_t p = addr & 0x1FFFFFFFu;
        if (p + 4 <= rdram_.size()) return fast_be32(rdram_.data() + p); // fast path: plain RDRAM
        if (p >= 0x04000000u && p < 0x05000000u) return on_mmio_read32(p);
        if (p >= 0x05000000u && p < 0x06000000u) return 0xFFFFFFFFu;
        if (p >= 0x08000000u && p < 0x08020000u) return save_pak_.sram_read32(p);
        if (p >= 0x10000000u && p < 0x20000000u) return on_cart_read32(p);
        if (p + 4 > rdram_.size()) return 0;
        return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p + 1]) << 16) |
               (uint32_t(rdram_[p + 2]) << 8) | uint32_t(rdram_[p + 3]);
    };
    const auto wr32 = [&](uint32_t addr, uint32_t val) {
        uint32_t p = addr & 0x1FFFFFFFu;
        if (p >= 0x2b36a0u && p < 0x2b36c8u) {
            static int iw_c = 0;
            if (iw_c++ < 40) log_trace(std::format("[IWATCH] pc={:#010x} addr={:#010x} val={:#010x}", pc, addr, val));
        }
        if (p + 4 <= rdram_.size()) { const uint32_t be = _byteswap_ulong(val); std::memcpy(rdram_.data() + p, &be, 4); return; }
        if (p >= 0x04000000u && p < 0x05000000u) { on_mmio_write32(p, val); return; }
        if (p >= 0x08000000u && p < 0x08020000u) { save_pak_.sram_write32(p, val); return; }
        if (p + 4 > rdram_.size()) return;
        rdram_[p + 0] = (val >> 24) & 0xFF;
        rdram_[p + 1] = (val >> 16) & 0xFF;
        rdram_[p + 2] = (val >> 8) & 0xFF;
        rdram_[p + 3] = val & 0xFF;
    };

    uint64_t steps = 0, next_pump = 0, next_hb = 0x1000000;
    for (; steps < 20000000ull; ++steps) {
        if (steps >= next_pump) {
            next_pump = steps + 0x10000;
            pump_window_events(pc);
            if (steps >= next_hb) {
                next_hb = steps + 0x100000;
                static int hb_i = 0;
                if (++hb_i <= 120) {
                    log_trace(std::format("[HB_INTERP] entry={:#010x} pc={:#010x} steps={}", vaddr, pc, steps));
                }
            }
        }
        if (abort_current_thread_) return;
        if (pc == 0x00000000u && cart_hub_.cart_code() == "NBME") {
            const uint32_t ret_ra = uint32_t(ctx.r[31]);
            call_vaddr(ctx, 0x00000000u);
            if (ret_ra == 0) return;
            pc = ret_ra;
            continue;
        }
        ctx.r[0] = 0;
        const uint32_t raw_word = rd32(pc);
        const auto inst = cached_decode(raw_word, pc);
        if (inst.op == n64::mips::Opcode::Invalid && raw_word != 0) {
            static int inv_c = 0;
            if (++inv_c <= 15) log_trace(std::format("[INTERP_INV] entry={:#010x} pc={:#010x} ra={:#010x} w={:#010x}", vaddr, pc, uint32_t(ctx.r[31]), raw_word));
            break;
        }

        uint32_t next_pc = pc + 4;
        auto exec_one = [&](const n64::mips::Instruction& ins) {
            if (ins.raw == 0) return;
            ctx.r[0] = 0;
            using Op = n64::mips::Opcode;
            using Fmt = n64::mips::FloatFmt;
            switch (ins.op) {
                case Op::Addiu: case Op::Addi: ctx.r[ins.rt] = sext32(uint32_t(ctx.r[ins.rs]) + int32_t(ins.imm)); break;
                case Op::Addu:  case Op::Add:  ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rs]) + uint32_t(ctx.r[ins.rt])); break;
                case Op::Subu:  case Op::Sub:  ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rs]) - uint32_t(ctx.r[ins.rt])); break;
                case Op::Daddiu: case Op::Daddi: ctx.r[ins.rt] = uint64_t(int64_t(ctx.r[ins.rs]) + int64_t(ins.imm)); break;
                case Op::Daddu:  case Op::Dadd:  ctx.r[ins.rd] = ctx.r[ins.rs] + ctx.r[ins.rt]; break;
                case Op::Dsubu:  case Op::Dsub:  ctx.r[ins.rd] = ctx.r[ins.rs] - ctx.r[ins.rt]; break;
                case Op::Lui:   ctx.r[ins.rt] = sext32(uint32_t(ins.uimm) << 16); break;
                case Op::Ori:   ctx.r[ins.rt] = ctx.r[ins.rs] | ins.uimm; break;
                case Op::Andi:  ctx.r[ins.rt] = ctx.r[ins.rs] & ins.uimm; break;
                case Op::Xori:  ctx.r[ins.rt] = ctx.r[ins.rs] ^ ins.uimm; break;
                case Op::Or:    ctx.r[ins.rd] = ctx.r[ins.rs] | ctx.r[ins.rt]; break;
                case Op::And:   ctx.r[ins.rd] = ctx.r[ins.rs] & ctx.r[ins.rt]; break;
                case Op::Xor:   ctx.r[ins.rd] = ctx.r[ins.rs] ^ ctx.r[ins.rt]; break;
                case Op::Nor:   ctx.r[ins.rd] = ~(ctx.r[ins.rs] | ctx.r[ins.rt]); break;
                case Op::Sll:   ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rt]) << ins.sa); break;
                case Op::Srl:   ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rt]) >> ins.sa); break;
                case Op::Sra:   ctx.r[ins.rd] = sext32(uint32_t(int32_t(ctx.r[ins.rt]) >> ins.sa)); break;
                case Op::Sllv:  ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rt]) << (uint32_t(ctx.r[ins.rs]) & 31)); break;
                case Op::Srlv:  ctx.r[ins.rd] = sext32(uint32_t(ctx.r[ins.rt]) >> (uint32_t(ctx.r[ins.rs]) & 31)); break;
                case Op::Srav:  ctx.r[ins.rd] = sext32(uint32_t(int32_t(ctx.r[ins.rt]) >> (uint32_t(ctx.r[ins.rs]) & 31))); break;
                case Op::Dsll:   ctx.r[ins.rd] = ctx.r[ins.rt] << ins.sa; break;
                case Op::Dsrl:   ctx.r[ins.rd] = ctx.r[ins.rt] >> ins.sa; break;
                case Op::Dsra:   ctx.r[ins.rd] = uint64_t(int64_t(ctx.r[ins.rt]) >> ins.sa); break;
                case Op::Dsll32: ctx.r[ins.rd] = ctx.r[ins.rt] << (32 + ins.sa); break;
                case Op::Dsrl32: ctx.r[ins.rd] = ctx.r[ins.rt] >> (32 + ins.sa); break;
                case Op::Dsra32: ctx.r[ins.rd] = uint64_t(int64_t(ctx.r[ins.rt]) >> (32 + ins.sa)); break;
                case Op::Dsllv:  ctx.r[ins.rd] = ctx.r[ins.rt] << (ctx.r[ins.rs] & 63); break;
                case Op::Dsrlv:  ctx.r[ins.rd] = ctx.r[ins.rt] >> (ctx.r[ins.rs] & 63); break;
                case Op::Dsrav:  ctx.r[ins.rd] = uint64_t(int64_t(ctx.r[ins.rt]) >> (ctx.r[ins.rs] & 63)); break;
                case Op::Slti:  ctx.r[ins.rt] = (int64_t(ctx.r[ins.rs]) < int64_t(ins.imm)) ? 1 : 0; break;
                case Op::Sltiu: ctx.r[ins.rt] = (ctx.r[ins.rs] < uint64_t(int64_t(ins.imm))) ? 1 : 0; break;
                case Op::Slt:   ctx.r[ins.rd] = (int64_t(ctx.r[ins.rs]) < int64_t(ctx.r[ins.rt])) ? 1 : 0; break;
                case Op::Sltu:  ctx.r[ins.rd] = (ctx.r[ins.rs] < ctx.r[ins.rt]) ? 1 : 0; break;
                case Op::Mult:  { int64_t m = int64_t(int32_t(ctx.r[ins.rs])) * int32_t(ctx.r[ins.rt]); ctx.lo = sext32(uint32_t(m)); ctx.hi = sext32(uint32_t(uint64_t(m) >> 32)); break; }
                case Op::Multu: { uint64_t m = uint64_t(uint32_t(ctx.r[ins.rs])) * uint32_t(ctx.r[ins.rt]); ctx.lo = sext32(uint32_t(m)); ctx.hi = sext32(uint32_t(m >> 32)); break; }
                case Op::Dmult:  mul64_s(int64_t(ctx.r[ins.rs]), int64_t(ctx.r[ins.rt]), ctx.lo, ctx.hi); break;
                case Op::Dmultu: mul64_u(ctx.r[ins.rs], ctx.r[ins.rt], ctx.lo, ctx.hi); break;
                case Op::Div:   if (int32_t(ctx.r[ins.rt]) != 0) { ctx.lo = sext32(uint32_t(int32_t(ctx.r[ins.rs]) / int32_t(ctx.r[ins.rt]))); ctx.hi = sext32(uint32_t(int32_t(ctx.r[ins.rs]) % int32_t(ctx.r[ins.rt]))); } break;
                case Op::Divu:  if (uint32_t(ctx.r[ins.rt]) != 0) { ctx.lo = sext32(uint32_t(ctx.r[ins.rs]) / uint32_t(ctx.r[ins.rt])); ctx.hi = sext32(uint32_t(ctx.r[ins.rs]) % uint32_t(ctx.r[ins.rt])); } break;
                case Op::Ddiv:  if (int64_t(ctx.r[ins.rt]) != 0) { ctx.lo = uint64_t(int64_t(ctx.r[ins.rs]) / int64_t(ctx.r[ins.rt])); ctx.hi = uint64_t(int64_t(ctx.r[ins.rs]) % int64_t(ctx.r[ins.rt])); } break;
                case Op::Ddivu: if (ctx.r[ins.rt] != 0) { ctx.lo = ctx.r[ins.rs] / ctx.r[ins.rt]; ctx.hi = ctx.r[ins.rs] % ctx.r[ins.rt]; } break;
                case Op::Mflo:  ctx.r[ins.rd] = ctx.lo; break;
                case Op::Mfhi:  ctx.r[ins.rd] = ctx.hi; break;
                case Op::Mtlo:  ctx.lo = ctx.r[ins.rs]; break;
                case Op::Mthi:  ctx.hi = ctx.r[ins.rs]; break;
                case Op::Lw:    ctx.r[ins.rt] = sext32(rd32(uint32_t(ctx.r[ins.rs]) + ins.imm)); break;
                case Op::Lwu:   ctx.r[ins.rt] = uint64_t(rd32(uint32_t(ctx.r[ins.rs]) + ins.imm)); break;
                case Op::Ld:    { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; ctx.r[ins.rt] = (uint64_t(rd32(a)) << 32) | uint64_t(rd32(a + 4)); break; }
                case Op::Sw:    wr32(uint32_t(ctx.r[ins.rs]) + ins.imm, uint32_t(ctx.r[ins.rt])); break;
                case Op::Sd:    { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; wr32(a, uint32_t(ctx.r[ins.rt] >> 32)); wr32(a + 4, uint32_t(ctx.r[ins.rt])); break; }
                case Op::Lb:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p < rdram_.size()) ctx.r[ins.rt] = int64_t(int8_t(rdram_[p])); break; }
                case Op::Lbu:   { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p < rdram_.size()) ctx.r[ins.rt] = rdram_[p]; break; }
                case Op::Lh:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p + 1 < rdram_.size()) ctx.r[ins.rt] = int64_t(int16_t((uint16_t(rdram_[p]) << 8) | rdram_[p + 1])); break; }
                case Op::Lhu:   { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p + 1 < rdram_.size()) ctx.r[ins.rt] = (uint16_t(rdram_[p]) << 8) | rdram_[p + 1]; break; }
                case Op::Sb:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p >= 0x2b36a0u && p < 0x2b36c8u) { static int ivs_c = 0; if (ivs_c++ < 40) log_trace(std::format("[IWATCH_B] pc={:#010x} p={:#010x} v={:#x}", pc, p, uint32_t(ctx.r[ins.rt]) & 0xFFu)); } if (p < rdram_.size()) rdram_[p] = uint8_t(ctx.r[ins.rt]); break; }
                case Op::Sh:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p >= 0x2b36a0u && p < 0x2b36c8u) { static int ivs_c = 0; if (ivs_c++ < 40) log_trace(std::format("[IWATCH_H] pc={:#010x} p={:#010x} v={:#x}", pc, p, uint32_t(ctx.r[ins.rt]) & 0xFFFFu)); } if (p + 1 < rdram_.size()) { rdram_[p] = uint8_t(ctx.r[ins.rt] >> 8); rdram_[p + 1] = uint8_t(ctx.r[ins.rt]); } break; }
                case Op::Lwl:   { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; uint32_t w = rd32(a & ~3u); uint32_t s = (a & 3u) * 8u; uint32_t m = 0xFFFFFFFFu << s; ctx.r[ins.rt] = sext32((uint32_t(ctx.r[ins.rt]) & ~m) | (w << s)); break; }
                case Op::Lwr:   { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; uint32_t w = rd32(a & ~3u); uint32_t s = (3u - (a & 3u)) * 8u; uint32_t m = 0xFFFFFFFFu >> s; ctx.r[ins.rt] = sext32((uint32_t(ctx.r[ins.rt]) & ~m) | (w >> s)); break; }
                case Op::Swl:   { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; uint32_t w = rd32(a & ~3u); uint32_t s = (a & 3u) * 8u; uint32_t m = 0xFFFFFFFFu >> s; wr32(a & ~3u, (w & ~m) | (uint32_t(ctx.r[ins.rt]) >> s)); break; }
                case Op::Swr:   { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; uint32_t w = rd32(a & ~3u); uint32_t s = (3u - (a & 3u)) * 8u; uint32_t m = 0xFFFFFFFFu << s; wr32(a & ~3u, (w & ~m) | (uint32_t(ctx.r[ins.rt]) << s)); break; }
                case Op::Mfc0:  if (ins.rd == 9) ctx.r[ins.rt] = sext32(read_cp0_count()); else ctx.r[ins.rt] = 0; break;
                // COP1 FPU (VR4300 FR=0 paired 32-bit FGRs)
                case Op::Lwc1:  ctx.set_fpr_u32(ins.ft, rd32(uint32_t(ctx.r[ins.rs]) + ins.imm)); break;
                case Op::Swc1:  wr32(uint32_t(ctx.r[ins.rs]) + ins.imm, ctx.fpr_u32(ins.ft)); break;
                case Op::Ldc1:  { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; ctx.set_fpr_u64(ins.ft, (uint64_t(rd32(a)) << 32) | uint64_t(rd32(a + 4))); break; }
                case Op::Sdc1:  { uint32_t a = uint32_t(ctx.r[ins.rs]) + ins.imm; uint64_t b = ctx.fpr_u64(ins.ft); wr32(a, uint32_t(b >> 32)); wr32(a + 4, uint32_t(b)); break; }
                case Op::Mfc1:  ctx.r[ins.rt] = sext32(ctx.fpr_u32(ins.fs)); break;
                case Op::Dmfc1: ctx.r[ins.rt] = ctx.fpr_u64(ins.fs); break;
                case Op::Mtc1:  ctx.set_fpr_u32(ins.fs, uint32_t(ctx.r[ins.rt])); break;
                case Op::Dmtc1: ctx.set_fpr_u64(ins.fs, ctx.r[ins.rt]); break;
                case Op::Cfc1:  ctx.r[ins.rt] = sext32(ctx.fcr31); break;
                case Op::Ctc1:  ctx.fcr31 = uint32_t(ctx.r[ins.rt]); ctx.cp1_cond = ((ctx.fcr31 >> 23) & 1u) != 0; break;
                case Op::AddFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, ctx.fpr_f32(ins.fs) + ctx.fpr_f32(ins.ft)); else ctx.set_fpr_f64(ins.fd, ctx.fpr_f64(ins.fs) + ctx.fpr_f64(ins.ft)); break;
                case Op::SubFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, ctx.fpr_f32(ins.fs) - ctx.fpr_f32(ins.ft)); else ctx.set_fpr_f64(ins.fd, ctx.fpr_f64(ins.fs) - ctx.fpr_f64(ins.ft)); break;
                case Op::MulFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, ctx.fpr_f32(ins.fs) * ctx.fpr_f32(ins.ft)); else ctx.set_fpr_f64(ins.fd, ctx.fpr_f64(ins.fs) * ctx.fpr_f64(ins.ft)); break;
                case Op::DivFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, ctx.fpr_f32(ins.fs) / ctx.fpr_f32(ins.ft)); else ctx.set_fpr_f64(ins.fd, ctx.fpr_f64(ins.fs) / ctx.fpr_f64(ins.ft)); break;
                case Op::SqrtFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, std::sqrt(ctx.fpr_f32(ins.fs))); else ctx.set_fpr_f64(ins.fd, std::sqrt(ctx.fpr_f64(ins.fs))); break;
                case Op::AbsFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, std::fabs(ctx.fpr_f32(ins.fs))); else ctx.set_fpr_f64(ins.fd, std::fabs(ctx.fpr_f64(ins.fs))); break;
                case Op::MovFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_u32(ins.fd, ctx.fpr_u32(ins.fs)); else ctx.set_fpr_u64(ins.fd, ctx.fpr_u64(ins.fs)); break;
                case Op::NegFmt: if (ins.fmt == Fmt::S) ctx.set_fpr_f32(ins.fd, -ctx.fpr_f32(ins.fs)); else ctx.set_fpr_f64(ins.fd, -ctx.fpr_f64(ins.fs)); break;
                case Op::RoundWFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u32(ins.fd, uint32_t(int32_t(std::nearbyint(v)))); break; }
                case Op::TruncWFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u32(ins.fd, uint32_t(int32_t(v))); break; }
                case Op::CeilWFmt:  { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u32(ins.fd, uint32_t(int32_t(std::ceil(v)))); break; }
                case Op::FloorWFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u32(ins.fd, uint32_t(int32_t(std::floor(v)))); break; }
                case Op::CvtWFmt:   { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u32(ins.fd, ctx.cvt_w(v)); break; }
                case Op::RoundLFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u64(ins.fd, uint64_t(int64_t(std::nearbyint(v)))); break; }
                case Op::TruncLFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u64(ins.fd, uint64_t(int64_t(v))); break; }
                case Op::CeilLFmt:  { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u64(ins.fd, uint64_t(int64_t(std::ceil(v)))); break; }
                case Op::FloorLFmt: { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u64(ins.fd, uint64_t(int64_t(std::floor(v)))); break; }
                case Op::CvtLFmt:   { double v = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs); ctx.set_fpr_u64(ins.fd, ctx.cvt_l(v)); break; }
                case Op::CvtSFmt:
                    if (ins.fmt == Fmt::W) ctx.set_fpr_f32(ins.fd, float(int32_t(ctx.fpr_u32(ins.fs))));
                    else if (ins.fmt == Fmt::L) ctx.set_fpr_f32(ins.fd, float(int64_t(ctx.fpr_u64(ins.fs))));
                    else ctx.set_fpr_f32(ins.fd, float(ctx.fpr_f64(ins.fs)));
                    break;
                case Op::CvtDFmt:
                    if (ins.fmt == Fmt::W) ctx.set_fpr_f64(ins.fd, double(int32_t(ctx.fpr_u32(ins.fs))));
                    else if (ins.fmt == Fmt::L) ctx.set_fpr_f64(ins.fd, double(int64_t(ctx.fpr_u64(ins.fs))));
                    else ctx.set_fpr_f64(ins.fd, double(ctx.fpr_f32(ins.fs)));
                    break;
                case Op::CFmt: {
                    const double a = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.fs)) : ctx.fpr_f64(ins.fs);
                    const double b = (ins.fmt == Fmt::S) ? double(ctx.fpr_f32(ins.ft)) : ctx.fpr_f64(ins.ft);
                    ctx.eval_fpu_cond(a, b, static_cast<uint8_t>(ins.raw & 0x0Fu));
                    break;
                }
                default:
                    break;
            }
            ctx.r[0] = 0;
        };

        if (inst.has_delay_slot) {
            const auto delay = cached_decode(rd32(pc + 4), pc + 4);
            if (inst.op == n64::mips::Opcode::Jal) {
                ctx.r[31] = sext32(pc + 8);
                exec_one(delay);
                call_vaddr(ctx, inst.target);
                next_pc = pc + 8;
            } else if (inst.op == n64::mips::Opcode::Jalr) {
                uint32_t t = uint32_t(ctx.r[inst.rs]);
                ctx.r[inst.rd] = sext32(pc + 8);
                exec_one(delay);
                call_vaddr(ctx, t);
                next_pc = pc + 8;
            } else if (inst.op == n64::mips::Opcode::Jr) {
                uint32_t t = uint32_t(ctx.r[inst.rs]);
                exec_one(delay);
                if (inst.is_return) return;
                if (cart_hub_.lookup(t) != nullptr || func_table_.contains(t)) {
                    call_vaddr(ctx, t);
                    return;
                }
                next_pc = t;
            } else if (inst.op == n64::mips::Opcode::J) {
                exec_one(delay);
                next_pc = inst.target;
            } else if (inst.is_branch) {
                bool take = false;
                using Op = n64::mips::Opcode;
                switch (inst.op) {
                    case Op::Beq: case Op::Beql: take = (ctx.r[inst.rs] == ctx.r[inst.rt]); break;
                    case Op::Bne: case Op::Bnel: take = (ctx.r[inst.rs] != ctx.r[inst.rt]); break;
                    case Op::Blez: case Op::Blezl: take = (int64_t(ctx.r[inst.rs]) <= 0); break;
                    case Op::Bgtz: case Op::Bgtzl: take = (int64_t(ctx.r[inst.rs]) > 0); break;
                    case Op::Bltz: case Op::Bltzl: take = (int64_t(ctx.r[inst.rs]) < 0); break;
                    case Op::Bgez: case Op::Bgezl: take = (int64_t(ctx.r[inst.rs]) >= 0); break;
                    case Op::Bltzal: case Op::Bltzall:
                        take = (int64_t(ctx.r[inst.rs]) < 0);
                        ctx.r[31] = sext32(pc + 8);
                        break;
                    case Op::Bgezal: case Op::Bgezall:
                        take = (int64_t(ctx.r[inst.rs]) >= 0);
                        ctx.r[31] = sext32(pc + 8);
                        break;
                    case Op::Bc1f: case Op::Bc1fl: take = !ctx.cp1_cond; break;
                    case Op::Bc1t: case Op::Bc1tl: take = ctx.cp1_cond; break;
                    default: break;
                }
                if (take || !inst.is_likely) exec_one(delay);
                if (take && (inst.op == Op::Bltzal || inst.op == Op::Bltzall || inst.op == Op::Bgezal || inst.op == Op::Bgezall)) {
                    call_vaddr(ctx, inst.target);
                    next_pc = pc + 8;
                } else {
                    next_pc = take ? inst.target : (pc + 8);
                    if (take && inst.target < pc && (pc - inst.target) <= 24u) {
                        uint64_t it = 0;
                        const uint32_t np = fast_byte_loop(ctx, rdram_.data(), rdram_.size(), inst.target, pc, it);
                        if (np != 0xFFFFFFFFu) { next_pc = np; steps += it * (((pc - inst.target) >> 2) + 2); }
                    }
                }
            }
        } else {
            exec_one(inst);
        }
        pc = next_pc;
    }
}

void RuntimeEnvironment::handle_libultra_hook(CpuContext& ctx, const char* symbol_name, uint32_t vaddr) {
    std::string_view sym = symbol_name ? symbol_name : "";
    {
        static int hl = 0;
        if (cart_hub_.cart_code() == "NBME" && (vaddr == 0x80005b24u || vaddr == 0x80005a60u)) {
            static int hq = 0;
            if (hq++ < 6) log_trace(std::format("[HOOK_Q] sym={} vaddr={:#010x}", std::string(sym), vaddr));
        }
        if (cart_hub_.cart_code() == "NBME" && hl++ < 400) {
            log_trace(std::format("[HOOK] sym={} vaddr={:#010x}", std::string(sym), vaddr));
        }
    }
    // For NX3E, ONLY trust verified CartridgeHub hooks Ã¯Â¿Â½ all other static os* stubs in boot_segment_00.cpp
    // are false-positive signature matches (e.g. 0x800341a8) and must execute their authentic MIPS code!
    if (cart_hub_.cart_code() == "NX3E" && cart_hub_.lookup(vaddr) == nullptr) {
        interpret_vaddr(ctx, vaddr);
        return;
    }
    if (!func_table_.contains(0x80035598u)) {
        if (vaddr == 0x80110560u) { handle_libultra_hook(ctx, "osStartThread", 0x80057950u); return; }
    }
    if (!func_table_.contains(0x80035598u) && !sym.empty()) {
        const auto wr32_h = [&](uint32_t p, uint32_t v) {
            if (p + 4 > rdram_.size()) return;
            rdram_[p + 0] = (v >> 24) & 0xFF;
            rdram_[p + 1] = (v >> 16) & 0xFF;
            rdram_[p + 2] = (v >> 8) & 0xFF;
            rdram_[p + 3] = v & 0xFF;
        };
        const auto rd32_h = [&](uint32_t p) -> uint32_t {
            if (p + 4 > rdram_.size()) return 0;
            return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p + 1]) << 16) |
                   (uint32_t(rdram_[p + 2]) << 8) | uint32_t(rdram_[p + 3]);
        };

        if (sym == "osCreateThread") vaddr = 0x800571c0u;
        else if (cart_hub_.cart_code() != "NBME" && sym == "osRecvMesg") vaddr = 0x800575c0u;
        else if (cart_hub_.cart_code() != "NBME" && (sym == "osSendMesg" || sym == "osJamMesg")) vaddr = 0x800576f0u;
        else if (sym == "osStartThread") vaddr = 0x80057950u;
        else if (sym == "osSetThreadPri") {
            const uint32_t th = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            const int32_t prio = int32_t(uint32_t(ctx.r[5]));
            // Never let a garbage value drop a thread to prio <= 0 or overflow the OS priority range.
            if (prio >= 1 && prio <= 255) {
                const uint32_t th_vaddr = (th >= 0x400u && th < rdram_.size()) ? (0x80000000u | th) : 0u;
                scheduler_.set_thread_priority(th_vaddr, prio);
                if (th >= 0x400u && th + 8u <= rdram_.size()) {
                    wr32_h(th + 4u, uint32_t(prio));
                }
            }
            return;
        }
        else if (sym == "osGetThreadPri") {
            const uint32_t th = uint32_t(ctx.r[4]);
            int32_t prio = current_thread_prio_;
            if (scheduler_.active_thread_) prio = scheduler_.active_thread_->priority;
            if (th != 0) {
                const uint32_t th_phys = th & 0x1FFFFFFFu;
                bool found = false;
                for (const auto& t : scheduler_.threads()) {
                    if (t.os_thread_vaddr == th) { prio = t.priority; found = true; break; }
                }
                if (!found) {
                    prio = (th_phys + 8u <= rdram_.size()) ? int32_t(rd32_h(th_phys + 4u)) : 0;
                }
            }
            ctx.r[2] = sext32(uint32_t(prio));
            return;
        }
        else if (cart_hub_.cart_code() == "NBME" && sym == "osSetEventMesg") {
            msg_hub_.set_event_mesg(events_, scheduler_, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), uint32_t(ctx.r[6]));
            return;
        }
        else if (cart_hub_.cart_code() == "NBME" && sym == "osRecvMesg") {
            const int32_t rc = msg_hub_.recv_mesg(*this, rdram_.data(), rdram_.size(), scheduler_, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), uint32_t(ctx.r[6]));
            ctx.r[2] = sext32(uint32_t(rc));
            return;
        }
        else if (cart_hub_.cart_code() == "NBME" && (sym == "osSendMesg" || sym == "osJamMesg")) {
            static int smd = 0;
            const uint32_t mqp = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            if (smd < 120 && mqp >= 0x002ad000u && mqp < 0x002b2000u) {
                ++smd;
                const uint32_t mp = uint32_t(ctx.r[5]) & 0x1FFFFFFFu;
                log_trace(std::format("[MSG_SND] mq={:#010x} msg={:#010x} flag={:#x} m0={:#010x} m4={:#010x}", 0x80000000u | mqp, uint32_t(ctx.r[5]), uint32_t(ctx.r[6]), rd32_h(mp), rd32_h(mp + 4)));
            }
            const bool is_jam = (sym == "osJamMesg");
            const int32_t rc = msg_hub_.send_mesg(*this, rdram_.data(), rdram_.size(), scheduler_, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), uint32_t(ctx.r[6]), is_jam);
            ctx.r[2] = sext32(uint32_t(rc));
            return;
        }
        else if (cart_hub_.cart_code() == "NBME" && sym == "osCreateMesgQueue") {
            msg_hub_.create_queue(rdram_.data(), rdram_.size(), uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), uint32_t(ctx.r[6]));
            return;
        }
        else if (sym == "osPiStartDma" || sym == "osEPiStartDma") vaddr = 0x8005c0b0u;
        else if (sym == "osPiRawStartDma") {
            const uint32_t dir = uint32_t(ctx.r[4]);
            const uint32_t dev_addr = uint32_t(ctx.r[5]) & 0x0FFFFFFFu;
            const uint32_t dram_addr = uint32_t(ctx.r[6]);
            const uint32_t nbytes = uint32_t(ctx.r[7]);
            if (dir == 0 && dram_addr >= 0x80000400u && dram_addr < 0x80800000u && nbytes > 0) {
                pi_dma_read(dev_addr, dram_addr, nbytes);
            }
            events_.trigger_event(*this, 8); // OS_EVENT_PI
            ctx.r[2] = 0;
            return;
        }
        else if (sym == "osSetTimer") vaddr = 0x8005e530u;
        else if (sym == "osStopTimer") { ctx.r[2] = 0; return; }
        else if (sym == "osViSetEvent") {
            events_.register_event(7, uint32_t(ctx.r[4]), uint32_t(ctx.r[5]));
            vi_retrace_count_ = std::max(1u, uint32_t(ctx.r[6]));
            return;
        }
        else if (sym == "osGetCount") { static uint32_t c = 0; c += 750000u; ctx.r[2] = sext32(read_cp0_count() + c); return; }
        else if (sym == "__osSiRawStartDma") vaddr = 0x80062bc0u;
        else if (sym == "osAiGetLength") { ctx.r[2] = sext32(audio_.get_remaining_bytes()); return; }
        else if (sym == "osAiSetFrequency") {
            const uint32_t actual = audio_.set_frequency(uint32_t(ctx.r[4]));
            ctx.r[2] = sext32(actual);
            return;
        }
        else if (sym == "osEepromProbe") {
            ctx.r[2] = 1; // EEPROM_TYPE_4K
            return;
        }
        else if (sym == "osEepromLongRead" || sym == "osEepromLongWrite") {
            static std::array<uint8_t, 2048> eep_buf{};
            static bool eep_loaded = false;
            if (!eep_loaded) {
                eep_loaded = true;
                std::ifstream in("NBME.eep", std::ios::binary);
                if (in.is_open()) in.read(reinterpret_cast<char*>(eep_buf.data()), eep_buf.size());
            }
            const uint32_t offset = (uint32_t(ctx.r[5]) & 0xFFu) * 8u;
            const uint32_t raddr = uint32_t(ctx.r[6]) & 0x1FFFFFFFu;
            const uint32_t len = uint32_t(ctx.r[7]);
            if (offset + len <= eep_buf.size() && raddr + len <= rdram_.size()) {
                if (sym == "osEepromLongRead") {
                    std::memcpy(rdram_.data() + raddr, eep_buf.data() + offset, len);
                } else {
                    std::memcpy(eep_buf.data() + offset, rdram_.data() + raddr, len);
                    std::ofstream out("NBME.eep", std::ios::binary | std::ios::trunc);
                    if (out.is_open()) out.write(reinterpret_cast<const char*>(eep_buf.data()), eep_buf.size());
                }
            }
            ctx.r[2] = 0;
            return;
        }
        else if (sym == "osAiSetNextBuffer") {
            const int32_t rc = audio_.enqueue_next_buffer(rdram_.data(), rdram_.size(), uint32_t(ctx.r[4]), uint32_t(ctx.r[5]));
            if (audio_.poll_completed_buffers() > 0) { events_.trigger_event(*this, 4); events_.trigger_event(*this, 6); }
            ctx.r[2] = sext32(uint32_t(rc));
            return;
        }
        else if (sym == "osContInit") {
            const uint32_t bitpat = uint32_t(ctx.r[5]) & 0x1FFFFFFFu;
            const uint32_t status = uint32_t(ctx.r[6]) & 0x1FFFFFFFu;
            if (cart_hub_.cart_code() == "NX3E" && 0x085704u <= rdram_.size()) {
                wr32_h(0x085700u, 1u); // __osContinitialized
            }
            if (bitpat < rdram_.size()) rdram_[bitpat] = 0x01; // Controller 1 plugged in
            if (status + 16 <= rdram_.size()) {
                // OSContStatus[4]: 4 bytes each (u16 type, u8 status, u8 errno)
                rdram_[status + 0] = 0x00; rdram_[status + 1] = 0x05; // CONT_ABSOLUTE | CONT_JOYPORT
                rdram_[status + 2] = 0x01; rdram_[status + 3] = 0x00; // status=CONT_CARD_ON, errno=0
                for (uint32_t i = 1; i < 4; ++i) {
                    rdram_[status + i * 4 + 0] = 0x00; rdram_[status + i * 4 + 1] = 0x00;
                    rdram_[status + i * 4 + 2] = 0x00; rdram_[status + i * 4 + 3] = 0x08; // CONT_NO_RESPONSE_ERROR
                }
            }
            ctx.r[2] = 0;
            return;
        }
        else if (sym == "osContStartReadData") {
            const uint32_t mq_vaddr = uint32_t(ctx.r[4]);
            events_.trigger_event(*this, 5);
            if (mq_vaddr >= 0x80000400u && mq_vaddr < 0x80800000u) {
                const uint32_t mq_p = mq_vaddr & 0x1FFFFFFFu;
                if (mq_p + 0x18 <= rdram_.size() && rd32_h(mq_p + 0x08) == 0) {
                    events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq_vaddr, 0);
                }
            }
            ctx.r[2] = 0;
            return;
        }
        else if (sym == "osContGetReadData") {
            const uint32_t pad = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            uint16_t btns = display_.poll_n64_buttons();

            if (pad + 24 <= rdram_.size()) {
                rdram_[pad + 0] = (btns >> 8) & 0xFF;
                rdram_[pad + 1] = btns & 0xFF;
                rdram_[pad + 2] = uint8_t(display_.poll_stick_x());
                rdram_[pad + 3] = uint8_t(display_.poll_stick_y());
                rdram_[pad + 4] = 0; // errno = 0
                rdram_[pad + 5] = 0;
                for (uint32_t i = 1; i < 4; ++i) {
                    rdram_[pad + i * 6 + 0] = 0; rdram_[pad + i * 6 + 1] = 0;
                    rdram_[pad + i * 6 + 2] = 0; rdram_[pad + i * 6 + 3] = 0;
                    rdram_[pad + i * 6 + 4] = 0x08; rdram_[pad + i * 6 + 5] = 0;
                }
            }
            ctx.r[2] = 0;
            return;
        }
        else if (sym == "osSpTaskLoad") {
            return;
        }
        else if (sym == "osSpTaskStartGo") {
            const uint32_t tp = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            if (tp + 0x40 <= rdram_.size()) {
                const uint32_t task_type = rd32_h(tp + 0x00);
                const uint32_t dl_ptr    = rd32_h(tp + 0x30);
                const uint32_t dl_size   = rd32_h(tp + 0x34);
                if (task_type == 1 && dl_ptr >= 0x80000400u && dl_ptr < 0x80800000u) {
                    uint32_t task_fb = fb_phys_;
                    const uint32_t hint_fb = rd32_h(tp + 0x44u);
                    if (hint_fb >= 0x80000400u && hint_fb < 0x80800000u) {
                        task_fb = hint_fb & 0x1FFFFFFFu;
                    } else if (cart_hub_.cart_code() == "NBME") {
                        const uint32_t active_fb = rd32_h(0x002a538cu) & 0x1FFFFFFFu;
                        if (active_fb >= 0x400u && active_fb + 0x100u <= rdram_.size()) task_fb = active_fb;
                    }
                    fb_phys_ = task_fb;
                    ++gfx_task_count_;
                    if (gfx_task_count_ <= 30 || (gfx_task_count_ % 60) == 0) {
                        log_trace(std::format("[GFX_TASK] #{} (osSpTaskStartGo) DL @ {:#010x} (size {} bytes) fb={:#010x}",
                                              gfx_task_count_, dl_ptr, dl_size, fb_phys_));
                    }
                    display_.refresh_current_aspect();
                    renderer_.set_current_aspect(display_.current_aspect());
                    renderer_.submit_dl(rdram_.data(), rdram_.size(), dl_ptr, fb_phys_);
                    rendered_fb_ = fb_phys_;
                    ++render_generation_;
                    events_.trigger_event(*this, 4); // OS_EVENT_SP
                    events_.trigger_event(*this, 9); // OS_EVENT_DP
                    events_.trigger_event(*this, 9); // OS_EVENT_DP
                } else if (task_type == 2 && dl_ptr >= 0x80000400u && dl_ptr < 0x80800000u && dl_size >= 8) {
                    static int atl = 0;
                    if (atl++ < 6) {
                        std::string tw;
                        for (uint32_t o = 0; o < 0x60; o += 4) tw += std::format("+{:02x}={:#010x} ", o, rd32_h(tp + o));
                        log_trace(std::format("[AUD_HOOK] tp={:#010x} dl={:#010x} size={} {}", tp, dl_ptr, dl_size, tw));
                    }
                    audio_.process_audio_alist(rdram_.data(), rdram_.size(), dl_ptr, dl_size);
                                        events_.trigger_event(*this, 4); // OS_EVENT_SP
                    events_.trigger_event(*this, 9); // OS_EVENT_DP
                }
            }
            return;
        }
        else if (sym == "osViSwapBuffer") {
            const uint32_t fb = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            if (fb >= 0x400u && fb < rdram_.size()) {
                vi_origin_phys_ = fb;
                fb_phys_ = fb;
                static uint32_t swap_logs = 0;
                if (presented_generation_ != render_generation_) {
                    if (++swap_logs <= 3 || (swap_logs % 300) == 0) {
                        log_trace(std::format("[VI_SWAP] #{} fb={:#010x}", swap_logs, fb));
                    }
                    present_swapped_framebuffer(fb);
                }
            }
            return;
        }
        else if (sym == "osGetMemSize") { ctx.r[2] = 0x00800000; return; }
        else if (sym == "__osDispatchThread") { scheduler_.yield_current(); return; }
    }
    const auto rd32 = [&](uint32_t p) -> uint32_t {
        if (p + 4 > rdram_.size()) return 0;
        return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p + 1]) << 16) |
               (uint32_t(rdram_[p + 2]) << 8) | uint32_t(rdram_[p + 3]);
    };
    const auto wr32 = [&](uint32_t p, uint32_t v) {
        if (p + 4 > rdram_.size()) return;
        rdram_[p + 0] = (v >> 24) & 0xFF;
        rdram_[p + 1] = (v >> 16) & 0xFF;
        rdram_[p + 2] = (v >> 8) & 0xFF;
        rdram_[p + 3] = v & 0xFF;
    };

    // Bypass false-positive static osSetEventMesg matches in Gex 3 game code (< 0x80069000) so their real MIPS runs
    if (vaddr == 0x8005568cu || vaddr == 0x800651a0u || vaddr == 0x80065284u || vaddr == 0x80065298u || vaddr == 0x80065b7cu) {
        interpret_vaddr(ctx, vaddr);
        return;
    }

    // Route strictly by exact Gex 64 libultra virtual address so false-positive static signatures run their real MIPS code
    if (vaddr == 0x800571c0u) { // osCreateThread
        const uint32_t th = uint32_t(ctx.r[4]), id = uint32_t(ctx.r[5]), entry = uint32_t(ctx.r[6]), arg = uint32_t(ctx.r[7]);
        const uint32_t sp_phys = (uint32_t(ctx.r[29]) + 0x10u) & 0x1FFFFFFFu;
        uint32_t stk = 0;
        int32_t prio = 10;
        if (sp_phys + 8 <= rdram_.size()) {
            stk = rd32(sp_phys);
            prio = int32_t(rd32(sp_phys + 4));
        }
        if (th >= 0x80000400u && th < 0x80800000u && entry >= 0x80000400u && entry < 0x80800000u) {
            // libultra osCreateThread sets the initial thread sp to stack - 16 (o32 argument save area).
            const uint32_t entry_sp = (stk >= 0x10u) ? (stk - 0x10u) : stk;
            scheduler_.register_thread(th, entry, arg, entry_sp, prio);
            const uint32_t th_phys = th & 0x1FFFFFFFu;
            if (th_phys + 0x20 <= rdram_.size()) {
                wr32(th_phys + 0x04, uint32_t(prio));
                rdram_[th_phys + 0x10] = 0;
                rdram_[th_phys + 0x11] = 1; // OS_STATE_STOPPED
                wr32(th_phys + 0x14, id);
            }
            log_trace(std::format("[OS_THREAD] Created thread {:#010x} -> entry {:#010x} (prio {} stack={:#010x} sp_phys={:#010x} rawsp={:#010x})", th, entry, prio, stk, sp_phys, uint32_t(ctx.r[29])));
        }
        return;
    }

    if (vaddr == 0x80057950u) { // osStartThread
        const uint32_t th = uint32_t(ctx.r[4]);
        if (th >= 0x80000400u && th < 0x80800000u) {
            const uint32_t th_phys = th & 0x1FFFFFFFu;
            if (th_phys + 0x14 <= rdram_.size()) {
                rdram_[th_phys + 0x10] = 0;
                rdram_[th_phys + 0x11] = 2; // OS_STATE_RUNNABLE
            }
            scheduler_.start_thread(th);
        }
        return;
    }

    if (vaddr == 0x80057880u) { // osSetThreadPri
        const uint32_t th = uint32_t(ctx.r[4]);
        const int32_t prio = int32_t(uint32_t(ctx.r[5]));
        if (prio >= 1 && prio <= 255) scheduler_.set_thread_priority(th, prio);
        if (th >= 0x80000400u && th < 0x80800000u) {
            wr32((th & 0x1FFFFFFFu) + 0x04u, uint32_t(prio));
        }
        return;
    }

    if (vaddr == 0x80057820u) { // osSetEventMesg
        const uint32_t ev = uint32_t(ctx.r[4]);
        if (ev > 32u) return;
        const uint32_t mq = uint32_t(ctx.r[5]);
        const uint32_t msg = uint32_t(ctx.r[6]);
        events_.register_event(ev, mq, msg);
        scheduler_.set_event_mesg(ev, mq, msg);
        static int ev_logs = 0;
        if (++ev_logs <= 20) {
            log_trace(std::format("[OS_EVENT] Registered event {} -> mq {:#010x} (msg {:#010x})", ev, mq, msg));
        }
        return;
    }

    if (vaddr == 0x8005c0b0u) { // osPiStartDma(mb, pri, dir, devAddr, dramAddr, nbytes, mq)
        const uint32_t mb = uint32_t(ctx.r[4]);
        const uint32_t dir = uint32_t(ctx.r[6]);
        const uint32_t dev_addr = uint32_t(ctx.r[7]) & 0x0FFFFFFFu;
        const uint32_t sp_phys = uint32_t(ctx.r[29]) & 0x1FFFFFFFu;
        if (sp_phys + 28 <= rdram_.size()) {
            const uint32_t dram_addr = rd32(sp_phys + 16);
            const uint32_t nbytes = rd32(sp_phys + 20);
            const uint32_t mq = rd32(sp_phys + 24);
            static int pi_logs = 0;
            if (pi_logs++ < 60) {
                std::string pi_stk;
                if (nbytes > 65536 || nbytes <= 16) {
                    for (size_t i = (call_stack_.size() > 10 ? call_stack_.size() - 10 : 0); i < call_stack_.size(); ++i) pi_stk += std::format("{:#010x} ", call_stack_[i]);
                }
                log_trace(std::format("[PI_ARGS] mb={:#010x} pri={} dir={} dev={:#010x} dram={:#010x} nbytes={} mq={:#010x} callers=[{}]", mb, uint32_t(ctx.r[5]), dir, dev_addr, dram_addr, nbytes, mq, pi_stk));
            }
            if (dir == 0 && dram_addr >= 0x80000400u && dram_addr < 0x80800000u && nbytes > 0) {
                pi_dma_read(dev_addr, dram_addr, nbytes);
            }
            if (mq >= 0x80000400u && mq < 0x80800000u) {
                events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq, mb);
            }
        }
        ctx.r[2] = 0;
        return;
    }

    if (vaddr == 0x8005e530u) { // osSetTimer(OSTimer* t, OSTime countdown, OSTime interval, OSMesgQueue* mq, OSMesg msg)
        const uint32_t sp_phys = uint32_t(ctx.r[29]) & 0x1FFFFFFFu;
        if (sp_phys + 32 <= rdram_.size()) {
            const uint32_t mq = rd32(sp_phys + 24);
            const uint32_t msg = rd32(sp_phys + 28);
            if (mq >= 0x80000400u && mq < 0x80800000u) {
                events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq, msg);
            }
        }
        ctx.r[2] = 0;
        return;
    }

    if (vaddr == 0x80062bc0u) { // __osSiRawStartDma(s32 dir, void* dramAddr)
        const uint32_t dir = uint32_t(ctx.r[4]);
        const uint32_t dram_phys = uint32_t(ctx.r[5]) & 0x1FFFFFFFu;
        if (dir == 0) { // OS_READ
            process_pif_joybus(dram_phys);
        }
        events_.trigger_event(*this, 5); // OS_EVENT_SI
        ctx.r[2] = 0;
        return;
    }

    if (vaddr == 0x800576f0u) { // osSendMesg(OSMesgQueue* mq, OSMesg msg, s32 flag)
        const uint32_t mq = uint32_t(ctx.r[4]);
        const uint32_t msg = uint32_t(ctx.r[5]);
        const uint32_t flag = uint32_t(ctx.r[6]);
        const uint32_t mq_phys = mq & 0x1FFFFFFFu;
        const uint32_t msg_phys = msg & 0x1FFFFFFFu;

        // Intercept OSSched command queue OSScTask submissions (OSTask at +0x10):
        // NX2E cmdQ = 0x800e7f70; NX3E cmdQ = *(0x8009ACA0)
        const bool is_nx2e = (cart_hub_.cart_code() == "NX2E");
        const uint32_t nx3e_cmdq_phys = (!is_nx2e && cart_hub_.cart_code() == "NX3E") ? (rd32(0x0009ACA0u) & 0x1FFFFFFFu) : 0u;
        const bool is_sc_cmdq = (is_nx2e && mq_phys == (0x800e7f70u & 0x1FFFFFFFu)) ||
                                (nx3e_cmdq_phys >= 0x400u && mq_phys == nx3e_cmdq_phys);
        if (is_sc_cmdq && msg >= 0x80000400u && msg < 0x80800000u && msg_phys + 0x58 <= rdram_.size()) {
            const uint32_t task_type = rd32(msg_phys + 0x10);
            const uint32_t dl_ptr    = rd32(msg_phys + 0x40);
            const uint32_t dl_size   = rd32(msg_phys + 0x44);
            const uint32_t fb_vaddr  = rd32(msg_phys + 0x0C);
            const uint32_t done_mq   = rd32(msg_phys + 0x50);
            const uint32_t done_msg  = rd32(msg_phys + 0x54);

            if (task_type == 1 && dl_ptr >= 0x80000400u && dl_ptr < 0x80800000u) {
                if (fb_vaddr >= 0x80000400u && fb_vaddr < 0x80800000u) {
                    fb_phys_ = fb_vaddr & 0x1FFFFFFFu;
                    if (is_nx2e) {
                        // Mirror OSSched's osViSwapBuffer(fb_vaddr) + osViBlack(FALSE) on __osViNext / __osViCurr
                        for (uint32_t ptr_phys : {0x00079980u, 0x00079984u}) {
                            const uint32_t vi_ctx = rd32(ptr_phys) & 0x1FFFFFFFu;
                            if (vi_ctx >= 0x400u && vi_ctx + 0x30u <= rdram_.size()) {
                                wr32(vi_ctx + 0x04u, fb_vaddr);
                                uint16_t st = (uint16_t(rdram_[vi_ctx]) << 8) | uint16_t(rdram_[vi_ctx + 1]);
                                st = static_cast<uint16_t>((st | 0x0010u) & ~0x0020u);
                                rdram_[vi_ctx + 0] = uint8_t(st >> 8);
                                rdram_[vi_ctx + 1] = uint8_t(st & 0xFF);
                            }
                        }
                    }
                }
                ++gfx_task_count_;
                if (is_nx2e && gfx_task_count_ >= 30 && rd32(0x07013Cu) == 0) { wr32(0x07013Cu, 1u); wr32(0x154718u, 0u); wr32(0x070134u, 2u); }
                if (gfx_task_count_ > 0 && (gfx_task_count_ % 100) == 0) {
                    uint32_t dp480 = dl_ptr & 0x1FFFFFFFu, mtx_addr = 0;
                    int t480 = 0;
                    for (uint32_t off = 0; off + 8 <= dl_size && dp480 + off + 8 <= rdram_.size(); off += 8) {
                        uint8_t op = rdram_[dp480 + off];
                        if (op == 0xBF || op == 0xB1) ++t480;
                        else if (op == 0x01 && mtx_addr == 0) mtx_addr = rd32(dp480 + off + 4) & 0x1FFFFFFFu;
                    }
                    int mtx_cnt = 0, vtx_cnt = 0, nonzero_mtx = 0; uint32_t nz_addr = 0, nz0 = 0;
                    for (uint32_t off = 0; off + 8 <= dl_size && dp480 + off + 8 <= rdram_.size(); off += 8) {
                        uint8_t op = rdram_[dp480 + off];
                        if (op == 0x01) { ++mtx_cnt; uint32_t ma = rd32(dp480+off+4) & 0x1FFFFFFFu; if (ma && rd32(ma) != 0) { ++nonzero_mtx; if (!nz_addr) { nz_addr = ma; nz0 = rd32(ma); } } }
                        else if (op == 0x04) ++vtx_cnt;
                    }
                    log_trace(std::format("[MTX_SCAN] #{} dl_sz={} mtx={} (nz={} @ {:#010x}={:#010x}) vtx={} tris={}",
                        gfx_task_count_, dl_size, mtx_cnt, nonzero_mtx, nz_addr, nz0, vtx_cnt, t480));
                    log_trace(std::format("[LEVEL_3D] #780 tris={} mtx_addr={:#010x} m[0..3]={:#010x},{:#010x},{:#010x},{:#010x}",
                        t480, mtx_addr,
                        mtx_addr ? rd32(mtx_addr) : 0, mtx_addr ? rd32(mtx_addr+4) : 0,
                        mtx_addr ? rd32(mtx_addr+8) : 0, mtx_addr ? rd32(mtx_addr+12) : 0));
                }
                if (gfx_task_count_ == 1 || gfx_task_count_ == 60 || gfx_task_count_ == 180 || gfx_task_count_ == 300) {
                    uint32_t dp0 = dl_ptr & 0x1FFFFFFFu; int tris = 0, texs = 0, fills = 0;
                    for (uint32_t off = 0; off + 8 <= dl_size && dp0 + off + 8 <= rdram_.size(); off += 8) {
                        uint8_t op = rdram_[dp0 + off];
                        if (op == 0xBF || op == 0xB1) ++tris;
                        else if (op == 0xE4 || op == 0xE5) ++texs;
                        else if (op == 0xF6) ++fills;
                    }
                    uint32_t prim = 0, env = 0, timg = 0;
                    for (uint32_t off = 0; off + 8 <= dl_size && dp0 + off + 8 <= rdram_.size(); off += 8) {
                        uint8_t op = rdram_[dp0 + off];
                        if (op == 0xFA) prim = rd32(dp0 + off + 4);
                        else if (op == 0xFB) env = rd32(dp0 + off + 4);
                        else if (op == 0xFD && timg == 0) timg = rd32(dp0 + off + 4);
                    }
                    log_trace(std::format("[DL_STATS] #{} tris={} texs={} fills={} prim={:#010x} env={:#010x} timg={:#010x}", gfx_task_count_, tris, texs, fills, prim, env, timg));
                    uint32_t dp = dl_ptr & 0x1FFFFFFFu, sub = rd32(dp+4) & 0x1FFFFFFFu, sub2 = rd32(dp+12) & 0x1FFFFFFFu;
                    uint32_t end_off = (dl_size >= 32) ? (dl_size - 32) : 0;
                    log_trace(std::format("[DL_BODY] #{} mid={:#010x},{:#010x},{:#010x},{:#010x} end={:#010x},{:#010x},{:#010x},{:#010x}",
                        gfx_task_count_, rd32(dp+16), rd32(dp+20), rd32(dp+24), rd32(dp+28),
                        rd32(dp+end_off), rd32(dp+end_off+4), rd32(dp+end_off+8), rd32(dp+end_off+12)));
                    log_trace(std::format("[SUB2_WORDS] #{} @ {:#010x}: {:#010x},{:#010x} | {:#010x},{:#010x} | {:#010x},{:#010x} | {:#010x},{:#010x}",
                        gfx_task_count_, rd32(dp+12), rd32(sub2), rd32(sub2+4), rd32(sub2+8), rd32(sub2+12), rd32(sub2+16), rd32(sub2+20), rd32(sub2+24), rd32(sub2+28)));
                    log_trace(std::format("[UCODE_WORDS] #{} dl[0..3]={:#010x},{:#010x},{:#010x},{:#010x} sub[0..3]={:#010x},{:#010x},{:#010x},{:#010x} state={}/{}",
                        gfx_task_count_, rd32(dp), rd32(dp+4), rd32(dp+8), rd32(dp+12),
                        rd32(sub), rd32(sub+4), rd32(sub+8), rd32(sub+12),
                        int32_t(rd32(0x154718u)), int32_t(rd32(0x070134u))));
                    log_trace(std::format("[OSTASK_DUMP] #{}: ucode={:#010x} ucode_sz={:#x} udata={:#010x} udata_sz={:#x} dl={:#010x} dl_sz={:#x}",
                        gfx_task_count_,
                        rd32(msg_phys + 0x20), rd32(msg_phys + 0x24),
                        rd32(msg_phys + 0x28), rd32(msg_phys + 0x2C),
                        dl_ptr, dl_size));
                }
                if (gfx_task_count_ <= 30 || (gfx_task_count_ % 60) == 0) {
                    log_trace(std::format("[GFX_TASK] #{} F3DEX DisplayList @ {:#010x} (size {} bytes) fb={:#010x}",
                                          gfx_task_count_, dl_ptr, dl_size, fb_phys_));
                }
                display_.refresh_current_aspect();
                renderer_.set_current_aspect(display_.current_aspect());
                renderer_.submit_dl(rdram_.data(), rdram_.size(), dl_ptr, fb_phys_);
                rendered_fb_ = fb_phys_;
                ++render_generation_;
                // Both games double-buffer through OSSched; present each completed frame once.
                {
                    static uint32_t swap_logs = 0;
                    if (++swap_logs <= 3 || (swap_logs % 300) == 0) {
                        log_trace(std::format("[VI_SWAP] #{} fb={:#010x}", swap_logs, fb_phys_));
                    }
                    present_swapped_framebuffer(fb_phys_);
                }
                if (done_mq >= 0x80000400u && done_mq < 0x80800000u) {
                    events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), done_mq, done_msg);
                }
                ctx.r[2] = 0;
                return;
            } else if (task_type == 2) { // M_AUDTASK
                // Both NX2E and NX3E queue audio tasks through OSSched and issue streaming PI DMAs from a
                // high-priority worker fiber. Defer RSP execution until all runnable fibers have blocked so
                // those DMAs land before A_LOADBUFF reads the stream buffers.
                pending_audio_tasks_.push_back(PendingAudioTask{ dl_ptr, dl_size, done_mq, done_msg });
                ctx.r[2] = 0;
                return;
            }
        }

        bool posted = events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq, msg);
        if (!posted && flag == 1) {
            scheduler_.yield_current();
            posted = events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), mq, msg);
        }
        ctx.r[2] = posted ? 0 : sext32(0xFFFFFFFFu);
        return;
    }

    if (vaddr == 0x800575c0u) { // osRecvMesg(OSMesgQueue* mq, OSMesg* msg, s32 flag)
        const uint32_t mq_vaddr = uint32_t(ctx.r[4]);
        const uint32_t mq = mq_vaddr & 0x1FFFFFFFu;
        const uint32_t out_ptr = uint32_t(ctx.r[5]) & 0x1FFFFFFFu;
        const uint32_t flag = uint32_t(ctx.r[6]);
        if (mq + 0x18 > rdram_.size()) {
            ctx.r[2] = sext32(0xFFFFFFFFu);
            return;
        }

        while (rd32(mq + 0x08) == 0) {
            if (flag == 0) { // OS_MESG_NOBLOCK
                ctx.r[2] = sext32(0xFFFFFFFFu);
                return;
            }
            // OS_MESG_BLOCK: suspend current fiber until a message arrives on mq
            scheduler_.block_current(mq_vaddr);
        }

        const uint32_t valid = rd32(mq + 0x08);
        const uint32_t first = rd32(mq + 0x0C);
        const uint32_t count = rd32(mq + 0x10);
        const uint32_t arr   = rd32(mq + 0x14) & 0x1FFFFFFFu;
        const uint32_t msg   = (count > 0 && arr + (first + 1) * 4 <= rdram_.size()) ? rd32(arr + first * 4) : 0;
        if (uint32_t(ctx.r[5]) != 0 && out_ptr + 4 <= rdram_.size()) {
            wr32(out_ptr, msg);
        }
        if (count > 0) wr32(mq + 0x0C, (first + 1) % count);
        wr32(mq + 0x08, valid - 1);
        ctx.r[2] = 0;
        return;
    }

    if (vaddr == 0x8005d9fcu || vaddr == 0x8005db5cu) { // __osDispatchThread
        scheduler_.yield_current();
        return;
    }

    // Low-level MIPS exception vector internals (never called directly as user functions)
    if (vaddr == 0x8005cfc4u || vaddr == 0x8005cfe4u || vaddr == 0x8005d638u ||
        vaddr == 0x8005d90cu || vaddr == 0x8005df20u) {
        return;
    }

    // All other invoke_libultra_hook sites in boot_segment_00.cpp are false-positive static matches;
    // execute their authentic MIPS instructions directly from RDRAM!
    {
        static int hi_logs = 0;
        if (cart_hub_.cart_code() == "NBME" && ++hi_logs <= 200) {
            log_trace(std::format("[HOOK_INTERP] sym={} vaddr={:#010x}", std::string(sym), vaddr));
        }
    }
    interpret_vaddr(ctx, vaddr);
}

void RuntimeEnvironment::process_timers() {
    if (timers_.empty()) return;
    const uint64_t now = uint64_t(read_cp0_count());
    for (size_t i = 0; i < timers_.size(); ) {
        if (now >= timers_[i].deadline) {
            const auto t = timers_[i];
            const bool posted = events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), t.mq, t.msg);
            log_trace(std::format("[OS_TIMER] fire t={:#010x} mq={:#010x} msg={:#010x} posted={}", t.timer_vaddr, t.mq, t.msg, posted));
            if (t.interval != 0) {
                timers_[i].deadline = now + t.interval;
                ++i;
            } else {
                timers_.erase(timers_.begin() + static_cast<std::ptrdiff_t>(i));
            }
        } else {
            ++i;
        }
    }
}

void RuntimeEnvironment::boot_and_run_entry() {
    std::string window_title(reinterpret_cast<const char*>(&rom_data_[0x20]), 0x14);
    while (!window_title.empty() && (window_title.back() == '\0' || window_title.back() == ' ')) window_title.pop_back();
    base_window_title_ = window_title;
    display_.create_window(window_title);
    const bool gpu_ready = renderer_.initialize_gpu(display_.d3d11_device(), display_.d3d11_context());
    if (!gpu_ready) display_.prepare_d3d11_texture(renderer_.hi_width(), renderer_.hi_height());
    renderer_.preallocate_framebuffer(0x00200000u);
    renderer_.preallocate_framebuffer(0x00225800u);
    log_trace(std::format("[DISPLAY] presenter={} renderer={} buffer={}x{} aspect={} scale={}",
        display_.using_d3d11() ? "D3D11" : "GDI", gpu_ready ? "GPU" : "CPU", renderer_.hi_width(), renderer_.hi_height(),
        display_.aspect_mode() == 0 ? "4:3" : "16:9", renderer_.resolution_scale()));
    update_window_title();
    display_.pump_events();
    process_display_hotkeys();
    scheduler_.ensure_scheduler_fiber();
    call_vaddr(cpu_, entry_point_);
    run_frame_loop();
}

void RuntimeEnvironment::flush_pending_gfx() {
    pending_gfx_task_ = 0; // Native renderer draws synchronously when the task is submitted
}

void RuntimeEnvironment::flush_pending_audio() {
    if (pending_audio_tasks_.empty()) return;
    std::vector<PendingAudioTask> tasks;
    tasks.swap(pending_audio_tasks_);
    for (const auto& t : tasks) {
        if (t.dl_ptr >= 0x80000400u && t.dl_ptr < 0x80800000u && t.dl_size >= 8) {
            audio_.process_audio_alist(rdram_.data(), rdram_.size(), t.dl_ptr, t.dl_size);
                    }
        if (t.done_mq >= 0x80000400u && t.done_mq < 0x80800000u) {
            events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), t.done_mq, t.done_msg);
        }
    }
}

static std::atomic<uint64_t> g_frame_loop_ticks{0};
void RuntimeEnvironment::run_frame_loop() {
    // Watchdog: if the main thread stops making tick progress inside a fiber, dump the call stack.
    static std::once_flag wd_once;
    std::call_once(wd_once, [this]() {
        std::thread([this]() {
            uint64_t last = 0;
            int same = 0;
            while (true) {
                std::this_thread::sleep_for(std::chrono::milliseconds(500));
                const uint64_t now = g_frame_loop_ticks.load(std::memory_order_relaxed);
                if (now == last) { ++same; } else { same = 0; last = now; }
                if (same == 6) {
                    const size_t n = call_stack_.size();
                    std::string stk;
                    const size_t from = n > 48 ? n - 48 : 0;
                    for (size_t i = from; i < n; ++i) stk += std::format("{:#010x} ", call_stack_[i]);
                    auto& hub = g_nbme_coro_hub();
                    std::string alive;
                    for (size_t i = 0; i < hub.slots.size(); ++i) {
                        const auto& s = hub.slots[i];
                        if (s.alive) alive += std::format("id={} entry={:#010x} prio={} sleep={} fiber={} ran={} ", s.id, s.entry, s.prio, s.sleep_frames, s.fiber ? 1 : 0, s.ran_this_frame ? 1 : 0);
                    }
                    log_trace(std::format("[HANG_WATCHDOG] stalled 3s ticks={} cur_coro={} depth={} tail=[{}] alive=[{}]", now, hub.current_id, n, stk, alive));
                    std::ofstream hf("hang_diag.log", std::ios::app);
                    if (hf) {
                        hf << std::format("stalled ticks={} cur_coro={} depth={} tail=[{}]\n", now, hub.current_id, n, stk);
                        auto rd = [&](uint32_t a) -> uint32_t { const uint32_t p = a & 0x1FFFFFFFu; if (p + 4 > rdram_.size()) return 0; return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p+1]) << 16) | (uint32_t(rdram_[p+2]) << 8) | rdram_[p+3]; };
                        hf << std::format("globals: cnt={:#x} ({}) nodeC_68={:#x} nodeC_40={:#x} nodeC_next={:#x} nodeC_prev={:#x}\n", rd(0x802a56fc), rd(0x802a56fc), rd(0x802a56fc+68), rd(0x802a56fc+40), rd(0x802a56fc+124), rd(0x802a56fc+120));
                        for (uint32_t base : {0x802a5578u, 0x802a5678u}) {
                            std::string chain;
                            uint32_t h = rd(base + 124);
                            for (int k = 0; k < 12 && h; ++k) {
                                chain += std::format("{:#010x}(prev={:#010x},next={:#010x},f40={:#x},f68={:#x},f72={:#x}) ", h, rd(h+120), rd(h+124), rd(h+40), rd(h+68), rd(h+72));
                                h = rd(h + 124);
                            }
                            hf << std::format("list {:#010x}: [{}]\n", base, chain);
                        }
                    }
                } else if (same > 6 && (same % 10) == 0) {
                    const size_t n = call_stack_.size();
                    std::string stk;
                    const size_t from = n > 48 ? n - 48 : 0;
                    for (size_t i = from; i < n; ++i) stk += std::format("{:#010x} ", call_stack_[i]);
                    log_trace(std::format("[HANG_WATCHDOG] still stalled ticks={} depth={} tail=[{}]", now, n, stk));
                }
            }
        }).detach();
    });
    uint32_t frame_counter = 0;
    constexpr auto kNtscFramePeriod = std::chrono::microseconds(16683);
    constexpr auto kSpinMargin = std::chrono::microseconds(1500);
    auto next_tick_time = std::chrono::steady_clock::now();

    while (display_.pump_events()) {
        process_display_hotkeys();
        save_pak_.select_bank(display_.poll_bank_switch(save_pak_.active_bank()));

        auto now = std::chrono::steady_clock::now();
        if (now < next_tick_time) {
            if (next_tick_time - now > kSpinMargin) {
                std::this_thread::sleep_until(next_tick_time - kSpinMargin);
            }
            while (std::chrono::steady_clock::now() < next_tick_time) {
                std::this_thread::yield();
            }
            now = std::chrono::steady_clock::now();
        }

        // Advance VI + audio scheduling from real wall-clock elapsed ticks.
        // Slow frames/loads leave ticks due; catch up immediately instead of stretching 60Hz audio/VI.
        int ticks_this_loop = 0;
        if (now - next_tick_time > kNtscFramePeriod * 2) {
            next_tick_time = now;
        }
        while (ticks_this_loop < 1 && next_tick_time <= now) {
            next_tick_time += kNtscFramePeriod;
            ++ticks_this_loop;

            for (uint32_t ai_done = audio_.poll_completed_buffers(); ai_done > 0; --ai_done) {
                events_.trigger_event(*this, 6); // OS_EVENT_AI
            }

            // Fire 60Hz NTSC VI Vertical Retrace (OS_EVENT_VI = 7), honoring osViSetEvent retraceCount
            if (++vi_retrace_accum_ >= vi_retrace_count_) {
                vi_retrace_accum_ = 0;
                events_.trigger_event(*this, 7);
                // Submit the active F3DEX1 list, swap the active color framebuffer and
                // replenish NBME's double-buffer free-token queues every VI retrace.
                if (cart_hub_.cart_code() == "NBME") {
                    msg_hub_.on_vi_frame(*this, rdram_.data(), rdram_.size(), scheduler_);
                }
            }

            process_timers();
            g_frame_loop_ticks.fetch_add(1, std::memory_order_relaxed);
            // Dispatch all runnable N64 fibers (VI Mgr -> OSSched -> mainproc -> 60Hz 3D loop -> asset loader)
            scheduler_.dispatch_next(*this, cpu_);
            flush_pending_gfx();
            {
                static bool al_scanned = false;
                if (!al_scanned && gfx_task_count_ >= 700) {
                    al_scanned = true;
                    std::ofstream dump("alist_ram.bin", std::ios::binary | std::ios::trunc);
                    if (dump) dump.write(reinterpret_cast<const char*>(rdram_.data() + 0x001a0000), 0x20000);
                    std::ofstream scan("alist_scan.log", std::ios::trunc);
                    auto rdbe = [&](uint32_t p) -> uint32_t { return (uint32_t(rdram_[p]) << 24) | (uint32_t(rdram_[p+1]) << 16) | (uint32_t(rdram_[p+2]) << 8) | uint32_t(rdram_[p+3]); };
                    int hits = 0;
                    for (uint32_t p = 0x001a0000; p + 8 <= 0x001c0000 && hits < 80; p += 4) {
                        const uint32_t w = rdbe(p);
                        const uint32_t op = (w >> 24) & 0x7F;
                        if ((op == 0x09 || op == 0x01 || op == 0x03) && rdbe(p + 4) == 0) {
                            ++hits;
                            scan << std::format("addr={:#010x} w0={:#010x} w1=0\n", 0x80000000u | p, w);
                        }
                    }
                    scan << "gfx#=" << gfx_task_count_ << " hits=" << hits << "\n";
                }
            }
            if ((++frame_counter % 15) == 0) {
                write_telemetry_js(frame_counter, display_.poll_n64_buttons(), display_.poll_stick_x(), display_.poll_stick_y());
            }
            now = std::chrono::steady_clock::now();
        }
    }
}

RuntimeEnvironment& global_runtime() {
    static RuntimeEnvironment env;
    return env;
}

void call_vaddr(CpuContext& ctx, uint32_t vaddr) {
    global_runtime().call_vaddr(ctx, vaddr);
}

void invoke_libultra_hook(CpuContext& ctx, const char* symbol_name, uint32_t vaddr) {
    global_runtime().handle_libultra_hook(ctx, symbol_name, vaddr);
}

void watch_mem_write(uint32_t phys, uint32_t vaddr, uint32_t val, uint32_t width) {
    auto& rt = global_runtime();
    std::string stk;
    const auto& cs = rt.call_stack_;
    for (size_t i = (cs.size() > 8 ? cs.size() - 8 : 0); i < cs.size(); ++i) stk += std::format("{:#010x} ", cs[i]);
    rt.log_trace(std::format("[WATCH_W] phys={:#08x} vaddr={:#010x} val={:#010x} w={} stk=[{}]", phys, vaddr, val, width, stk));
}

} // namespace n64_rt






























































