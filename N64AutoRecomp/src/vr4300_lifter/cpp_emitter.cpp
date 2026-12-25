#include "vr4300_lifter/cpp_emitter.hpp"
#include "vr4300_lifter/fpu_alu_ops.hpp"
#include "n64_analyzer/vr4300_decoder.hpp"
#include <bit>
#include <format>
#include <fstream>
#include <unordered_set>

namespace n64::lifter {

CppEmitter::CppEmitter(const RomImage& rom,
                       const AnalysisReport& report,
                       const std::vector<LibultraMatch>& os_matches,
                       FaultLogger& logger)
    : rom_(rom), report_(report), logger_(logger) {
    for (const auto& m : os_matches) {
        hooked_symbols_[m.vaddr] = m.symbol_name;
    }
}

void CppEmitter::write_runtime_header(const std::filesystem::path& out_dir) const {
    std::ofstream out(out_dir / "n64_recomp_ctx.hpp");
    out << R"(#pragma once
#include "n64_runtime/runtime_core.hpp"
#include "n64_runtime/overlay_hub.hpp"
#include <bit>
#include <cmath>
#include <cstring>

namespace n64_rt {

template <typename T>
inline T mem_read(CpuContext& ctx, uint32_t vaddr) {
    static uint32_t mem_pump_ctr = 0;
    if ((++mem_pump_ctr & 0x3FFFu) == 0) n64_rt::global_runtime().pump_window_events(vaddr);
    const uint32_t phys = vaddr & 0x1FFFFFFFu;
    if constexpr (sizeof(T) == 4) {
        if (phys >= 0x04000000u && phys < 0x05000000u) return static_cast<T>(n64_rt::global_runtime().on_mmio_read32(phys));
        if (phys >= 0x05000000u && phys < 0x06000000u) return static_cast<T>(0xFFFFFFFFu);
        if (phys >= 0x08000000u && phys < 0x08020000u) return static_cast<T>(n64_rt::global_runtime().save_pak().sram_read32(phys));
        if (phys >= 0x10000000u && phys < 0x20000000u) return static_cast<T>(n64_rt::global_runtime().on_cart_read32(phys));
    }
    T val{};
    if (phys + sizeof(T) <= 0x800000u && ctx.rdram) {
        std::memcpy(&val, ctx.rdram + phys, sizeof(T));
        if constexpr (sizeof(T) == 2) val = static_cast<T>((static_cast<uint16_t>(val) >> 8) | (static_cast<uint16_t>(val) << 8));
        else if constexpr (sizeof(T) == 4) val = static_cast<T>(_byteswap_ulong(static_cast<uint32_t>(val)));
        else if constexpr (sizeof(T) == 8) val = static_cast<T>(_byteswap_uint64(static_cast<uint64_t>(val)));
    }
    return val;
}

template <typename T>
inline void mem_write(CpuContext& ctx, uint32_t vaddr, T val) {
    static uint32_t mem_pump_ctr = 0;
    if ((++mem_pump_ctr & 0x3FFFu) == 0) n64_rt::global_runtime().pump_window_events(vaddr);
    const uint32_t phys = vaddr & 0x1FFFFFFFu;
    if (phys >= 0x08000000u && phys < 0x08020000u) {
        if constexpr (sizeof(T) == 4) n64_rt::global_runtime().save_pak().sram_write32(phys, static_cast<uint32_t>(val));
        return;
    }
    if (phys >= 0x04000000u && phys < 0x05000000u) {
        if constexpr (sizeof(T) == 4) {
            n64_rt::global_runtime().on_mmio_write32(phys, static_cast<uint32_t>(val));
        } else if constexpr (sizeof(T) == 8) {
            n64_rt::global_runtime().on_mmio_write32(phys, static_cast<uint32_t>(static_cast<uint64_t>(val) >> 32));
            n64_rt::global_runtime().on_mmio_write32(phys + 4, static_cast<uint32_t>(val));
        }
        return;
    }
    if (phys + sizeof(T) <= 0x800000u && ctx.rdram) {
        if constexpr (sizeof(T) == 2) val = static_cast<T>((static_cast<uint16_t>(val) >> 8) | (static_cast<uint16_t>(val) << 8));
        else if constexpr (sizeof(T) == 4) val = static_cast<T>(_byteswap_ulong(static_cast<uint32_t>(val)));
        else if constexpr (sizeof(T) == 8) val = static_cast<T>(_byteswap_uint64(static_cast<uint64_t>(val)));
        std::memcpy(ctx.rdram + phys, &val, sizeof(T));
    }
}

void call_vaddr(CpuContext& ctx, uint32_t vaddr);
void invoke_libultra_hook(CpuContext& ctx, const char* symbol_name, uint32_t vaddr);

} // namespace n64_rt
)";

    std::ofstream runner(out_dir / "src" / "main_runner.cpp");
    runner << std::format(R"(#include "n64_recomp_ctx.hpp"
#include "n64_runtime/overlay_hub.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commdlg.h>
#pragma comment(lib, "comdlg32.lib")
#else
#include <SDL3/SDL.h>
#endif

extern const std::unordered_map<uint32_t, n64_rt::RecompFunc> kRecompFunctionTable;

namespace {{

constexpr const char* kTargetCartCode = "{0}";

std::string read_n64_cart_code(const std::filesystem::path& p) {{
    std::ifstream f(p, std::ios::binary);
    if (!f) return {{}};
    std::array<uint8_t, 64> hdr{{}};
    f.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()));
    if (f.gcount() < 64) return {{}};
    if (hdr[0] == 0x37 && hdr[1] == 0x80 && hdr[2] == 0x40 && hdr[3] == 0x12) {{
        for (size_t i = 0; i < 64; i += 2) std::swap(hdr[i], hdr[i + 1]);
    }} else if (hdr[0] == 0x40 && hdr[1] == 0x12 && hdr[2] == 0x37 && hdr[3] == 0x80) {{
        for (size_t i = 0; i < 64; i += 4) {{
            std::swap(hdr[i], hdr[i + 3]);
            std::swap(hdr[i + 1], hdr[i + 2]);
        }}
    }} else if (!(hdr[0] == 0x80 && hdr[1] == 0x37 && hdr[2] == 0x12 && hdr[3] == 0x40)) {{
        return {{}};
    }}
    return std::string(reinterpret_cast<const char*>(&hdr[0x3B]), 4);
}}

bool is_n64_rom_ext(const std::filesystem::path& p) {{
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) {{ return static_cast<char>(std::tolower(c)); }});
    return ext == ".z64" || ext == ".n64" || ext == ".v64";
}}

std::filesystem::path find_rom_auto(const std::filesystem::path& exe_dir) {{
    const std::vector<std::filesystem::path> dirs = {{
        exe_dir,
        std::filesystem::current_path(),
        exe_dir / ".." / ".." / ".." / "N64_ROMs",
        exe_dir / ".." / "N64_ROMs",
        exe_dir / "N64_ROMs"
    }};
    std::error_code ec;
    for (const auto& dir : dirs) {{
        if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) continue;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {{
            if (!entry.is_regular_file(ec) || !is_n64_rom_ext(entry.path())) continue;
            if (read_n64_cart_code(entry.path()) == kTargetCartCode) {{
                return std::filesystem::weakly_canonical(entry.path(), ec);
            }}
        }}
    }}
    return {{}};
}}

std::filesystem::path pick_rom_dialog(const std::filesystem::path& initial_dir) {{
#ifdef _WIN32
    char file_buf[MAX_PATH] = {{}};
    std::string init_str = initial_dir.string();
    OPENFILENAMEA ofn{{}};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = "N64 ROM Files (*.z64;*.n64;*.v64)\0*.z64;*.n64;*.v64\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrInitialDir = init_str.empty() ? nullptr : init_str.c_str();
    ofn.lpstrTitle = "Select N64 ROM";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (GetOpenFileNameA(&ofn)) {{
        return std::filesystem::path(file_buf);
    }}
    return {{}};
#else
    (void)initial_dir;
    if (!SDL_Init(SDL_INIT_VIDEO)) return {{}};
    struct DialogState {{ bool done = false; std::string picked; }} st;
    const SDL_DialogFileFilter filters[] = {{ {{ "N64 ROM Files", "z64;n64;v64" }}, {{ "All Files", "*" }} }};
    SDL_ShowOpenFileDialog([](void* ud, const char* const* filelist, int) {{
        auto* s = static_cast<DialogState*>(ud);
        if (filelist && filelist[0]) s->picked = filelist[0];
        s->done = true;
    }}, &st, nullptr, filters, 2, nullptr, false);
    while (!st.done) {{ SDL_PumpEvents(); SDL_Delay(10); }}
    if (!st.picked.empty()) return std::filesystem::path(st.picked);
    return {{}};
#endif
}}

}} // namespace

#ifdef _WIN32
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {{
    const int argc = __argc;
    char** argv = __argv;
    bool want_console = false;
    for (int i = 1; i < argc; ++i) {{
        if (std::string(argv[i]) == "--console") want_console = true;
    }}
    if (want_console) {{
        if (!AttachConsole(ATTACH_PARENT_PROCESS)) AllocConsole();
        FILE* con_out = nullptr;
        freopen_s(&con_out, "CONOUT$", "w", stdout);
        freopen_s(&con_out, "CONOUT$", "w", stderr);
        freopen_s(&con_out, "CONIN$", "r", stdin);
        if (HWND con = GetConsoleWindow()) ShowWindow(con, SW_SHOW);
    }}
    char exe_buf[MAX_PATH] = {{}};
    GetModuleFileNameA(nullptr, exe_buf, MAX_PATH);
    const std::filesystem::path exe_dir = std::filesystem::path(exe_buf).parent_path();
#else
int main(int argc, char** argv) {{
    std::error_code exe_ec;
    const std::filesystem::path exe_dir = std::filesystem::read_symlink("/proc/self/exe", exe_ec).parent_path();
#endif

    std::filesystem::path rom_path;
    for (int i = 1; i < argc; ++i) {{
        const std::string arg = argv[i];
        if (arg == "--console") continue;
        rom_path = arg;
        break;
    }}
    if (rom_path.empty()) {{
        std::error_code ec;
        if (!exe_dir.empty()) std::filesystem::current_path(exe_dir, ec);
        rom_path = find_rom_auto(exe_dir);
        if (rom_path.empty()) {{
            rom_path = pick_rom_dialog(exe_dir);
        }}
        if (rom_path.empty()) {{
            return 0;
        }}
    }}

    auto& rt = n64_rt::global_runtime();
    if (!rt.load_rom(rom_path.string())) {{
        std::cerr << "Failed to load ROM into 8MB RDRAM: " << rom_path.string() << "\n";
        return 1;
    }}
    rt.register_function_table(kRecompFunctionTable);
    rt.boot_and_run_entry();
    rt.run_frame_loop();

    std::ofstream log_file("runtime_trace.log");
    for (const auto& line : rt.trace_log()) log_file << line << "\n";
    std::cout << "Execution finished. Trace entries: " << rt.trace_log().size()
              << " | PI DMAs: " << rt.dma_log().size() << "\n";
    return 0;
}}
)", rom_.header().game_code);
}

void CppEmitter::write_project_cmake(const std::filesystem::path& out_dir) const {
    std::ofstream out(out_dir / "CMakeLists.txt");
    out << std::format(R"(cmake_minimum_required(VERSION 3.24)
project({0}_Recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(TOOLKIT_DIR "${{CMAKE_CURRENT_SOURCE_DIR}}/../N64AutoRecomp")
include_directories("${{TOOLKIT_DIR}}/include" .)

add_library(n64_rom_analyzer STATIC
    "${{TOOLKIT_DIR}}/src/n64_analyzer/rom_loader.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/vr4300_decoder.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/fault_logger.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/code_analyzer.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/zlib_inflate.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/overlay_scanner.cpp"
    "${{TOOLKIT_DIR}}/src/n64_analyzer/libultra_detector.cpp"
)

if(WIN32)
    add_library(n64_native_runtime STATIC
        "${{TOOLKIT_DIR}}/src/n64_runtime/runtime_core.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/os_scheduler.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/os_events.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/win32_display.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/f3dex2_renderer.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/n64_audio.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/save_pak.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/audio_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/cartridge_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/overlay_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/message_hub.cpp"
    )
    target_link_libraries(n64_native_runtime PUBLIC n64_rom_analyzer)
    file(GLOB RECOMP_SOURCES "src/*.cpp")
    add_executable({0}_Recomp ${{RECOMP_SOURCES}})
    target_link_libraries({0}_Recomp PRIVATE n64_native_runtime user32 gdi32 winmm hid comdlg32 d3d11 dxgi d3dcompiler)
    set_target_properties({0}_Recomp PROPERTIES WIN32_EXECUTABLE TRUE)
else()
    find_package(SDL3 REQUIRED)
    find_package(OpenGL REQUIRED)
    include_directories("${{CMAKE_CURRENT_SOURCE_DIR}}/include/linux_shims")
    add_library(n64_native_runtime STATIC
        "${{TOOLKIT_DIR}}/src/n64_runtime/runtime_core.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/os_scheduler.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/os_events.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/sdl3_display.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/f3dex2_renderer.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/n64_audio.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/save_pak.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/audio_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/cartridge_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/overlay_hub.cpp"
        "${{TOOLKIT_DIR}}/src/n64_runtime/message_hub.cpp"
    )
    set(CMAKE_CXX_FLAGS "${{CMAKE_CXX_FLAGS}} -include \"${{TOOLKIT_DIR}}/include/n64_runtime/posix_compat.hpp\" -Wno-narrowing")
    target_link_libraries(n64_native_runtime PUBLIC n64_rom_analyzer SDL3::SDL3 OpenGL::GL pthread dl)
    file(GLOB RECOMP_SOURCES "src/*.cpp")
    add_executable({0}_Recomp ${{RECOMP_SOURCES}})
    target_compile_options({0}_Recomp PRIVATE -Wno-narrowing)
    target_link_libraries({0}_Recomp PRIVATE n64_native_runtime)
endif()
)", rom_.header().game_code);
}
std::string CppEmitter::emit_function_cpp(const DiscoveredFunction& fn, EmitStats& stats) const {
    if (auto it = hooked_symbols_.find(fn.start_vaddr); it != hooked_symbols_.end()) {
        stats.libultra_hooks_emitted++;
        return std::format("void {}(n64_rt::CpuContext& ctx) {{\n    n64_rt::invoke_libultra_hook(ctx, \"{}\", {:#010x}u);\n}}\n",
                           fn.name, it->second, fn.start_vaddr);
    }

    std::unordered_set<uint32_t> valid_labels;
    std::unordered_set<uint32_t> branch_targets;
    for (uint32_t scan_pc = fn.start_vaddr; scan_pc < fn.end_vaddr; scan_pc += 4) {
        const size_t scan_off = fn.rom_offset + (scan_pc - fn.start_vaddr);
        if (scan_off + 4 > rom_.size()) break;
        valid_labels.insert(scan_pc);
        const auto scan_inst = mips::decode_instruction(rom_.read_u32(scan_off), scan_pc);
        if ((scan_inst.is_branch || scan_inst.op == mips::Opcode::J || scan_inst.op == mips::Opcode::Jal) &&
            scan_inst.target != 0) {
            branch_targets.insert(scan_inst.target);
        }
    }
    std::unordered_set<uint32_t> targeted_delay_slots;
    for (uint32_t scan_pc = fn.start_vaddr; scan_pc < fn.end_vaddr; scan_pc += 4) {
        const size_t scan_off = fn.rom_offset + (scan_pc - fn.start_vaddr);
        if (scan_off + 4 > rom_.size()) break;
        const auto scan_inst = mips::decode_instruction(rom_.read_u32(scan_off), scan_pc);
        if (scan_inst.has_delay_slot && scan_off + 8 <= rom_.size()) {
            if (branch_targets.contains(scan_pc + 4)) targeted_delay_slots.insert(scan_pc + 4);
            scan_pc += 4;
        }
    }

    std::string out = std::format("void {}(n64_rt::CpuContext& ctx) {{\n    ctx.r[0] = 0;\n", fn.name);
    for (uint32_t pc = fn.start_vaddr; pc < fn.end_vaddr; pc += 4) {
        const size_t off = fn.rom_offset + (pc - fn.start_vaddr);
        if (off + 4 > rom_.size()) break;

        out += std::format("L_{:08X}:;\n", pc);
        const auto inst = mips::decode_instruction(rom_.read_u32(off), pc);

        if (inst.has_delay_slot && off + 8 <= rom_.size()) {
            const auto delay_inst = mips::decode_instruction(rom_.read_u32(off + 4), pc + 4);
            const std::string delay_cpp = translate_single_instruction(delay_inst, stats);

            if (inst.op == mips::Opcode::Jal) {
                out += delay_cpp + "\n";
                out += std::format("    n64_rt::call_vaddr(ctx, {:#010x}u); if (n64_rt::global_runtime().abort_current_thread_) return;\n", inst.target);
            } else if (inst.op == mips::Opcode::Jalr) {
                out += std::format("    {{ uint32_t target = static_cast<uint32_t>(ctx.r[{}]);\n{}\n    n64_rt::call_vaddr(ctx, target); }}\n", inst.rs, delay_cpp);
            } else if (inst.op == mips::Opcode::Jr && inst.is_return) {
                out += delay_cpp + "\n    return;\n";
            } else if (inst.op == mips::Opcode::Jr && !inst.is_return) {
                out += std::format("    {{ uint32_t target = static_cast<uint32_t>(ctx.r[{}]);\n{}\n    n64_rt::call_vaddr(ctx, target); return; }}\n", inst.rs, delay_cpp);
            } else if (inst.op == mips::Opcode::J) {
                out += delay_cpp + "\n";
                if (inst.target == pc) out += "    return; // idle spin loop\n"; else if (inst.target == pc) out += "    return; // idle spin loop\n"; else if (valid_labels.contains(inst.target)) out += std::format("    {{ if (n64_rt::global_runtime().abort_current_thread_) return; goto L_{:08X}; }}\n", inst.target);
                else
                    out += std::format("    n64_rt::call_vaddr(ctx, {:#010x}u); if (n64_rt::global_runtime().abort_current_thread_) return; return;\n", inst.target);
            } else if (inst.is_branch && valid_labels.contains(inst.target)) {
                std::string cond = "false";
                if (inst.op == mips::Opcode::Beq || inst.op == mips::Opcode::Beql) cond = std::format("ctx.r[{}] == ctx.r[{}]", inst.rs, inst.rt);
                else if (inst.op == mips::Opcode::Bne || inst.op == mips::Opcode::Bnel) cond = std::format("ctx.r[{}] != ctx.r[{}]", inst.rs, inst.rt);
                else if (inst.op == mips::Opcode::Blez || inst.op == mips::Opcode::Blezl) cond = std::format("static_cast<int64_t>(ctx.r[{}]) <= 0", inst.rs);
                else if (inst.op == mips::Opcode::Bgtz || inst.op == mips::Opcode::Bgtzl) cond = std::format("static_cast<int64_t>(ctx.r[{}]) > 0", inst.rs);
                else if (inst.op == mips::Opcode::Bltz || inst.op == mips::Opcode::Bltzl) cond = std::format("static_cast<int64_t>(ctx.r[{}]) < 0", inst.rs);
                else if (inst.op == mips::Opcode::Bgez || inst.op == mips::Opcode::Bgezl) cond = std::format("static_cast<int64_t>(ctx.r[{}]) >= 0", inst.rs);
                else if (inst.op == mips::Opcode::Bc1t || inst.op == mips::Opcode::Bc1tl) cond = "ctx.cp1_cond";
                else if (inst.op == mips::Opcode::Bc1f || inst.op == mips::Opcode::Bc1fl) cond = "!ctx.cp1_cond";

                const bool self_branch = (inst.target == pc);
                if (inst.is_likely) {
                    if (self_branch) out += std::format("    if ({}) {{\n{}\n        n64_rt::global_runtime().cooperative_yield();\n        goto L_{:08X};\n    }}\n", cond, delay_cpp, inst.target);
                    else out += std::format("    if ({}) {{\n{}\n        goto L_{:08X};\n    }}\n", cond, delay_cpp, inst.target);
                } else {
                    if (self_branch) out += std::format("    {{ bool take = ({});\n{}\n    if (take) {{ n64_rt::global_runtime().cooperative_yield(); if (n64_rt::global_runtime().abort_current_thread_) return; goto L_{:08X}; }} }}\n", cond, delay_cpp, inst.target);
                    else out += std::format("    {{ bool take = ({});\n{}\n    if (take) {{ if (n64_rt::global_runtime().abort_current_thread_) return; goto L_{:08X}; }} }}\n", cond, delay_cpp, inst.target);
                }
            } else {
                out += delay_cpp + "\n";
            }
            if (targeted_delay_slots.contains(pc + 4)) {
                if (valid_labels.contains(pc + 8)) {
                    out += std::format("    goto L_{:08X};\n", pc + 8);
                    out += std::format("L_{:08X}:;\n", pc + 4);
                    out += delay_cpp + "\n";
                } else {
                    out += std::format("L_{:08X}:;\n", pc + 4);
                    out += delay_cpp + "\n";
                    out += "    return;\n";
                }
            }
            pc += 4; // Skip delay slot on next iteration
        } else {
            out += translate_single_instruction(inst, stats) + "\n";
        }
    }
    out += "}\n";
    return out;
}

EmitStats CppEmitter::emit_project(const std::filesystem::path& out_dir) const {
    EmitStats stats{};
    std::filesystem::create_directories(out_dir / "src");
    write_runtime_header(out_dir);
    write_project_cmake(out_dir);

    std::ofstream manifest(out_dir / "src" / "recomp_manifest.cpp");
    manifest << "#include \"n64_recomp_ctx.hpp\"\n#include <unordered_map>\n\n";

    std::ofstream funcs_cpp(out_dir / "src" / "boot_segment_00.cpp");
    funcs_cpp << "#include \"n64_recomp_ctx.hpp\"\n\n";

    for (const auto& [vaddr, fn] : report_.functions) {
        manifest << std::format("void {}(n64_rt::CpuContext& ctx);\n", fn.name);
        funcs_cpp << emit_function_cpp(fn, stats) << "\n";
        stats.functions_emitted++;
    }

    manifest << "\nstruct RecompEntry { uint32_t vaddr; n64_rt::RecompFunc fn; };\n"
             << "static const RecompEntry kRecompEntries[] = {\n";
    for (const auto& [vaddr, fn] : report_.functions) {
        manifest << std::format("    {{ {:#010x}u, &{} }},\n", vaddr, fn.name);
    }
    manifest << "};\n\n"
             << "extern const std::unordered_map<uint32_t, n64_rt::RecompFunc> kRecompFunctionTable = []() {\n"
             << "    std::unordered_map<uint32_t, n64_rt::RecompFunc> m;\n"
             << "    m.reserve(sizeof(kRecompEntries) / sizeof(kRecompEntries[0]));\n"
             << "    for (const auto& e : kRecompEntries) m.emplace(e.vaddr, e.fn);\n"
             << "    return m;\n"
             << "}();\n";

    logger_.log(FaultSeverity::Info, "CPP_EMIT", report_.boot_vaddr_start, 0x1000, 0,
                std::format("Emitted {} C++20 functions ({} libultra hooks, {} instructions).",
                            stats.functions_emitted, stats.libultra_hooks_emitted, stats.instructions_translated));
    return stats;
}

EmitStats CppEmitter::emit_overlay_unit(const std::filesystem::path& out_dir, uint32_t base_vaddr) const {
    EmitStats stats{};
    const auto src_dir = out_dir / "src";
    std::filesystem::create_directories(src_dir);
    const std::string tag = std::format("overlay_{:08x}", base_vaddr);
    std::ofstream cpp(src_dir / (tag + ".cpp"));
    cpp << "#include \"recomp_runtime.hpp\"\n\nnamespace n64_recomp {\n\n";
    for (const auto& [vaddr, fn] : report_.functions) {
        cpp << emit_function_cpp(fn, stats) << "\n";
        stats.functions_emitted++;
    }
    cpp << "void register_" << tag << "(std::unordered_map<uint32_t, n64_rt::RecompFunc>& table) {\n";
    for (const auto& [vaddr, fn] : report_.functions) {
        cpp << std::format("    table[{:#010x}u] = &{};\n", vaddr, fn.name);
    }
    cpp << "}\n\n} // namespace n64_recomp\n";
    return stats;
}

} // namespace n64::lifter







































