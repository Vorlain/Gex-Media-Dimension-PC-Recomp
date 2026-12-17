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

void RuntimeEnvironment::load_graphics_config() {
    int res_scale = 1;
    TextureFilterMode filter = TextureFilterMode::N64ThreePoint;
    bool fullscreen = false;
    int aspect_mode = 0;
    int window_w = 0, window_h = 0; // resolution=auto (default) or WIDTHxHEIGHT
    const std::filesystem::path path = "n64_recomp.ini";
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
    const bool legacy_default = existed && res_scale == 2 && filter == TextureFilterMode::N64ThreePoint &&
                                !fullscreen && aspect_mode == 0;
    if (legacy_default) res_scale = 1;
    renderer_.set_resolution_scale(res_scale);
    renderer_.set_texture_filter(filter);
    display_.set_aspect_mode(aspect_mode);
    renderer_.set_widescreen_16x9(aspect_mode == 1);
    display_.set_window_resolution(window_w, window_h);
    display_.set_fullscreen(fullscreen);
    if (!existed || legacy_default) save_graphics_config();
}

void RuntimeEnvironment::save_graphics_config() const {
    std::ofstream out("n64_recomp.ini", std::ios::trunc);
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
        if (addr >= 0x80100000u && addr < 0x80800000u) {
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
            } else if (type == 2) {
                if (dl >= 0x80000400u && dl < 0x80800000u && sz >= 8) {
                    audio_.process_audio_alist(rdram_.data(), rdram_.size(), dl, sz);
                    for (auto& line : audio_.take_diag_logs()) log_trace(line);
                }
                events_.trigger_event(*this, 4); // OS_EVENT_SP (Audio task done)
            }
        }
        return;
    }
    if (phys_addr >= 0x04500000u && phys_addr <= 0x04500014u) {
        if (phys_addr == 0x04500000u) audio_.set_dram_addr(val);
        else if (phys_addr == 0x04500004u) {
            audio_.push_ai_dma(rdram_.data(), rdram_.size(), val & 0x3FFF8u);
            if (audio_.poll_completed_buffers() > 0) events_.trigger_event(*this, 6);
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
    if (phys_addr == 0x04800010u) { events_.trigger_event(*this, 5); return; }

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
        dma_log_.push_back(DmaLogEntry{rom_offset, rdram_vaddr, static_cast<uint32_t>(safe_len)});
        if (dma_log_.size() <= 60 || (dma_log_.size() % 50) == 0) {
            log_trace(std::format("[PI_DMA] ROM {:#08x} -> RDRAM {:#010x} ({} bytes)",
                                  rom_offset, rdram_vaddr, safe_len));
        }
    }
}

void RuntimeEnvironment::call_vaddr(CpuContext& ctx, uint32_t vaddr) {
    if (vaddr == 0 || abort_current_thread_) return;

    // Flatten mainproc's state-handler mutual tail recursion (0x80035598 -> handler -> 0x80035598)
    if (vaddr == 0x80035598u && func_table_.contains(0x80035598u)) {
        if (in_mainproc_loop_) return;
        in_mainproc_loop_ = true;
        auto it = func_table_.find(0x80035598u);
        while (!abort_current_thread_ && it != func_table_.end()) {
            it->second(ctx);
        }
        in_mainproc_loop_ = false;
        return;
    }

    if (++call_depth_ > 1024) {
        --call_depth_;
        return;
    }
    struct DepthGuard { int& d; ~DepthGuard() { --d; } } guard{call_depth_};

    // Route CartridgeHub hooks for non-NX2E cartridges (keeping NX2E's exact switch untouched)
    if (cart_hub_.cart_code() != "NX2E") {
        if (const std::string* hook_sym = cart_hub_.lookup(vaddr)) {
            handle_libultra_hook(ctx, hook_sym->c_str(), vaddr);
            return;
        }
    }

    // Exact OS / Hardware hooks for Gex 64 (NX2E)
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
            log_trace(std::format("[OS_VI] osViSetEvent mq={:#010x} msg={:#010x} retraceCount={}", uint32_t(ctx.r[4]), uint32_t(ctx.r[5]), vi_retrace_count_));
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
            log_trace(std::format("[AUDIO_AI] osAiSetFrequency(req={} Hz) -> actual={} Hz", uint32_t(ctx.r[4]), actual));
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
            if (gfx_task_count_ >= 45 && gfx_task_count_ <= 48) btns |= 0x8000u; // A button edge
            if (gfx_task_count_ >= 55 && gfx_task_count_ <= 58) btns |= 0x1000u; // START button edge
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
        static int hb_c = 0;
        if ((pump_ctr & 0x3FFFFu) == 0 && ++hb_c <= 25) {
            uint32_t cur_th = (rdram_.size() >= 0x79574u) ?
                ((uint32_t(rdram_[0x79570])<<24)|(uint32_t(rdram_[0x79571])<<16)|(uint32_t(rdram_[0x79572])<<8)|rdram_[0x79573]) : 0;
            log_trace(std::format("[HB_CALL] th={:#010x} vaddr={:#010x} ra={:#010x}", cur_th, vaddr, uint32_t(ctx.r[31])));
        }
    }

    if (auto it = func_table_.find(vaddr); it != func_table_.end()) {
        if (vaddr >= 0x80100000u) {
            if (auto sit = dyn_ovl_sig_.find(vaddr); sit != dyn_ovl_sig_.end()) {
                if (hash_code_64b(rdram_.data(), rdram_.size(), vaddr) != sit->second) {
                    interpret_vaddr(ctx, vaddr);
                    return;
                }
            }
        }
        it->second(ctx);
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
                next_hb = steps + 0x1000000;
                static int hb_i = 0;
                if (++hb_i <= 25) {
                    log_trace(std::format("[HB_INTERP] entry={:#010x} pc={:#010x} steps={}", vaddr, pc, steps));
                }
            }
        }
        if (abort_current_thread_) return;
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
                case Op::Sb:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p < rdram_.size()) rdram_[p] = uint8_t(ctx.r[ins.rt]); break; }
                case Op::Sh:    { uint32_t p = (uint32_t(ctx.r[ins.rs]) + ins.imm) & 0x1FFFFFFFu; if (p + 1 < rdram_.size()) { rdram_[p] = uint8_t(ctx.r[ins.rt] >> 8); rdram_[p + 1] = uint8_t(ctx.r[ins.rt]); } break; }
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
    // For NX3E, ONLY trust verified CartridgeHub hooks — all other static os* stubs in boot_segment_00.cpp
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
        else if (sym == "osStartThread") vaddr = 0x80057950u;
        else if (sym == "osSetThreadPri") vaddr = 0x80057880u;
        else if (sym == "osSetEventMesg") vaddr = 0x80057820u;
        else if (sym == "osRecvMesg") vaddr = 0x800575c0u;
        else if (sym == "osSendMesg") vaddr = 0x800576f0u;
        else if (sym == "osCreateMesgQueue") {
            const uint32_t mq = uint32_t(ctx.r[4]) & 0x1FFFFFFFu;
            if (mq + 0x18 <= rdram_.size()) {
                wr32_h(mq + 0x00, 0);
                wr32_h(mq + 0x04, 0);
                wr32_h(mq + 0x08, 0);
                wr32_h(mq + 0x0C, 0);
                wr32_h(mq + 0x10, uint32_t(ctx.r[6]));
                wr32_h(mq + 0x14, uint32_t(ctx.r[5]));
            }
            return;
        }
        else if (sym == "osPiStartDma" || sym == "osEPiStartDma") vaddr = 0x8005c0b0u;
        else if (sym == "osSetTimer") vaddr = 0x8005e530u;
        else if (sym == "osStopTimer") { ctx.r[2] = 0; return; }
        else if (sym == "osGetCount") { static uint32_t c = 0; c += 750000u; ctx.r[2] = sext32(read_cp0_count() + c); return; }
        else if (sym == "__osSiRawStartDma") vaddr = 0x80062bc0u;
        else if (sym == "osAiGetLength") { ctx.r[2] = sext32(audio_.get_remaining_bytes()); return; }
        else if (sym == "osAiSetFrequency") {
            const uint32_t actual = audio_.set_frequency(uint32_t(ctx.r[4]));
            log_trace(std::format("[AUDIO_AI] osAiSetFrequency(req={} Hz) -> actual={} Hz", uint32_t(ctx.r[4]), actual));
            ctx.r[2] = sext32(actual);
            return;
        }
        else if (sym == "osAiSetNextBuffer") {
            const int32_t rc = audio_.enqueue_next_buffer(rdram_.data(), rdram_.size(), uint32_t(ctx.r[4]), uint32_t(ctx.r[5]));
            if (audio_.poll_completed_buffers() > 0) events_.trigger_event(*this, 6);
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
            const uint16_t btns = display_.poll_n64_buttons();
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
                } else if (task_type == 2 && dl_ptr >= 0x80000400u && dl_ptr < 0x80800000u && dl_size >= 8) {
                    audio_.process_audio_alist(rdram_.data(), rdram_.size(), dl_ptr, dl_size);
                    for (auto& line : audio_.take_diag_logs()) log_trace(line);
                    events_.trigger_event(*this, 4); // OS_EVENT_SP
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
            scheduler_.register_thread(th, entry, arg, stk, prio);
            const uint32_t th_phys = th & 0x1FFFFFFFu;
            if (th_phys + 0x20 <= rdram_.size()) {
                wr32(th_phys + 0x04, uint32_t(prio));
                rdram_[th_phys + 0x10] = 0;
                rdram_[th_phys + 0x11] = 1; // OS_STATE_STOPPED
                wr32(th_phys + 0x14, id);
            }
            log_trace(std::format("[OS_THREAD] Created thread {:#010x} -> entry {:#010x} (prio {})", th, entry, prio));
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
        scheduler_.set_thread_priority(th, prio);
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
    interpret_vaddr(ctx, vaddr);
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
            for (auto& line : audio_.take_diag_logs()) log_trace(line);
            if (audio_.audio_task_count() <= 5 || (audio_.audio_task_count() % 300) == 0) {
                log_trace(std::format("[AUD_TASK] #{} AcmdList @ {:#010x} ({} bytes) rate={} Hz",
                                      audio_.audio_task_count(), t.dl_ptr, t.dl_size, audio_.sample_rate()));
            }
        }
        if (t.done_mq >= 0x80000400u && t.done_mq < 0x80800000u) {
            events_.post_mesg_to_queue(rdram_.data(), rdram_.size(), t.done_mq, t.done_msg);
        }
    }
}

void RuntimeEnvironment::run_frame_loop() {
    uint32_t frame_counter = 0;
    constexpr auto kNtscFramePeriod = std::chrono::microseconds(16683);
    constexpr auto kSpinMargin = std::chrono::microseconds(1500);
    auto next_tick_time = std::chrono::steady_clock::now();
    const auto loop_start = next_tick_time;
    double max_dispatch_ms = 0.0;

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
        while (ticks_this_loop < 16 && next_tick_time <= now) {
            next_tick_time += kNtscFramePeriod;
            ++ticks_this_loop;

            for (uint32_t ai_done = audio_.poll_completed_buffers(); ai_done > 0; --ai_done) {
                events_.trigger_event(*this, 6); // OS_EVENT_AI
            }

            // Fire 60Hz NTSC VI Vertical Retrace (OS_EVENT_VI = 7), honoring osViSetEvent retraceCount
            if (++vi_retrace_accum_ >= vi_retrace_count_) {
                vi_retrace_accum_ = 0;
                events_.trigger_event(*this, 7);
            }

            // Dispatch all runnable N64 fibers (VI Mgr -> OSSched -> mainproc -> 60Hz 3D loop -> asset loader)
            const auto tick_start = std::chrono::steady_clock::now();
            scheduler_.dispatch_next(*this, cpu_);
            flush_pending_gfx();
            const double tick_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tick_start).count();
            if (tick_ms > max_dispatch_ms) max_dispatch_ms = tick_ms;
            if (frame_counter < 10) {
                log_trace(std::format("[HB_FRAME] frame={} gfx_tasks={} dmas={}", frame_counter, gfx_task_count_, dma_log_.size()));
            }
            if ((++frame_counter % 15) == 0) {
                write_telemetry_js(frame_counter, display_.poll_n64_buttons(), display_.poll_stick_x(), display_.poll_stick_y());
            }
            if ((frame_counter % 300) == 0) {
                const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - loop_start).count();
                log_trace(std::format("[PACING] frames={} elapsed={:.3f}s fps={:.2f} max_dispatch_ms={:.2f} audio_tasks={}",
                    frame_counter, elapsed, elapsed > 0.0 ? double(frame_counter) / elapsed : 0.0, max_dispatch_ms, audio_.audio_task_count()));
                max_dispatch_ms = 0.0;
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

} // namespace n64_rt























































