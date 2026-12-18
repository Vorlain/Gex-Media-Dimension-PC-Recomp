#include "launcher_config.hpp"
#include <commdlg.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <vector>

namespace fs = std::filesystem;

const std::vector<std::string>& available_resolutions() {
    static const std::vector<std::string> kRes = {
        "auto", "640x480", "800x600", "1024x768", "1280x720",
        "1280x800", "1600x900", "1920x1080", "2560x1440", "2560x1600", "3840x2160"
    };
    return kRes;
}

void resolve_resolution_dimensions(const std::string& res_str, int& out_w, int& out_h) {
    if (res_str != "auto") {
        int w = 0, h = 0;
        if (std::sscanf(res_str.c_str(), "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240) {
            out_w = w;
            out_h = h;
            return;
        }
    }
    out_w = std::max(640, GetSystemMetrics(SM_CXSCREEN));
    out_h = std::max(480, GetSystemMetrics(SM_CYSCREEN));
}

static std::string to_lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Reads N64 cartridge code (e.g. "NX2E" for Gex 64, "NX3E" for Gex 3) across .z64, .v64, and .n64 endianness
std::string detect_n64_cart_code(const fs::path& rom_path) {
    std::ifstream in(rom_path, std::ios::binary);
    if (!in.is_open()) return {};
    uint8_t hdr[64]{};
    in.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
    if (in.gcount() < 64) return {};

    // Normalize endianness to big-endian (.z64)
    if (hdr[0] == 0x37 && hdr[1] == 0x80) { // .v64 byte-swapped
        for (size_t i = 0; i < 64; i += 2) std::swap(hdr[i], hdr[i + 1]);
    } else if (hdr[0] == 0x40 && hdr[1] == 0x12) { // .n64 little-endian
        for (size_t i = 0; i < 64; i += 4) {
            std::swap(hdr[i], hdr[i + 3]);
            std::swap(hdr[i + 1], hdr[i + 2]);
        }
    }
    if (hdr[0] != 0x80 || hdr[1] != 0x37 || hdr[2] != 0x12 || hdr[3] != 0x40) return {};
    std::string code(4, ' ');
    for (size_t i = 0; i < 4; ++i) code[i] = static_cast<char>(hdr[0x3B + i]);
    return code;
}

bool prompt_user_for_rom(HWND owner, const std::string& expected_code, const char* title, fs::path& out_rom) {
    char file_buf[MAX_PATH]{};
    OPENFILENAMEA ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrFilter = "N64 ROM Files (*.z64;*.n64;*.v64)\0*.z64;*.n64;*.v64\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    std::string init_dir = std::filesystem::exists("N64_ROMs") ? std::filesystem::absolute("N64_ROMs").string() : "";
    if (!init_dir.empty()) ofn.lpstrInitialDir = init_dir.c_str();
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameA(&ofn)) return false;

    fs::path chosen(file_buf);
    std::string code = detect_n64_cart_code(chosen);
    if (code != expected_code) {
        std::string msg = "Selected ROM has cartridge ID '" + (code.empty() ? "UNKNOWN" : code) +
                          "', expected '" + expected_code + "'.";
        MessageBoxA(owner, msg.c_str(), "Invalid N64 ROM", MB_OK | MB_ICONWARNING);
        return false;
    }
    out_rom = chosen;
    return true;
}

static void scan_dir_for_roms(const fs::path& dir, GamePaths& p) {
    std::error_code ec;
    if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) return;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const auto ext = to_lower(entry.path().extension().string());
        if (ext != ".z64" && ext != ".n64" && ext != ".v64") continue;
        const std::string code = detect_n64_cart_code(entry.path());
        if (code == "NX2E" && p.gex64_rom.empty()) p.gex64_rom = entry.path();
        if (code == "NX3E" && p.gex3_rom.empty())  p.gex3_rom  = entry.path();
    }
}

static std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        if (c == '\\') out += "\\\\";
        else if (c == '"') out += "\\\"";
        else out += c;
    }
    return out;
}

static std::string extract_json_string(const std::string& json, const std::string& key) {
    const std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return {};
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return {};
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return {};
    std::string val;
    for (size_t i = pos + 1; i < json.size(); ++i) {
        if (json[i] == '\\' && i + 1 < json.size()) {
            val += json[++i];
        } else if (json[i] == '"') {
            break;
        } else {
            val += json[i];
        }
    }
    return val;
}

static void load_recomp_launcher_json(GamePaths& p) {
    std::ifstream in(p.root_dir / "recomplauncher.json");
    if (!in.is_open()) return;
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string r64 = extract_json_string(content, "gex64_rom");
    const std::string r3  = extract_json_string(content, "gex3_rom");
    if (!r64.empty() && fs::exists(r64)) p.gex64_rom = r64;
    if (!r3.empty()  && fs::exists(r3))  p.gex3_rom  = r3;
}

static void save_recomp_launcher_json(const GamePaths& p, const LauncherSettings& s) {
    std::ofstream out(p.root_dir / "recomplauncher.json");
    if (!out.is_open()) return;
    out << "{\n"
        << "  \"collection\": \"Gex: The Media Dimension Collection\",\n"
        << "  \"games\": [\n"
        << "    { \"id\": \"NX2E\", \"title\": \"Gex 64: Enter the Gecko\", \"exe\": \"" << json_escape(p.gex64_exe.string()) << "\", \"rom\": \"" << json_escape(p.gex64_rom.string()) << "\" },\n"
        << "    { \"id\": \"NX3E\", \"title\": \"Gex 3: Deep Cover Gecko\", \"exe\": \"" << json_escape(p.gex3_exe.string())  << "\", \"rom\": \"" << json_escape(p.gex3_rom.string())  << "\" }\n"
        << "  ],\n"
        << "  \"paths\": {\n"
        << "    \"gex64_rom\": \"" << json_escape(p.gex64_rom.string()) << "\",\n"
        << "    \"gex3_rom\": \""  << json_escape(p.gex3_rom.string())  << "\"\n"
        << "  },\n"
        << "  \"settings\": {\n"
        << "    \"resolution\": \""     << json_escape(s.resolution)     << "\",\n"
        << "    \"res_scale\": "         << s.res_scale                  << ",\n"
        << "    \"texture_filter\": \"" << json_escape(s.texture_filter) << "\",\n"
        << "    \"fullscreen\": "        << (s.fullscreen ? "true" : "false") << ",\n"
        << "    \"aspect_mode\": \""    << json_escape(s.aspect_mode)    << "\",\n"
        << "    \"controller_type\": \"" << json_escape(s.controller_type) << "\",\n"
    << "    \"rumble\": "            << (s.rumble ? "true" : "false")     << "\n"
        << "  }\n"
        << "}\n";
}
GamePaths detect_game_paths() {
    GamePaths p;
    char exe_buf[MAX_PATH]{};
    GetModuleFileNameA(nullptr, exe_buf, MAX_PATH);
    fs::path exe_dir = fs::path(exe_buf).parent_path();
    fs::path cur = exe_dir;
    for (int i = 0; i < 4; ++i) {
        if (fs::exists(cur / "N64AutoRecomp") || fs::exists(cur / "Gex64_Recomp") || fs::exists(cur / "N64_ROMs")) {
            p.root_dir = cur;
            break;
        }
        if (cur.has_parent_path()) cur = cur.parent_path();
    }
    if (p.root_dir.empty()) p.root_dir = exe_dir;

    p.roms_dir    = p.root_dir / "N64_ROMs";
    p.recomp_proj = p.root_dir / "N64AutoRecomp";
    p.recomp_cli  = p.recomp_proj / "build" / "Release" / "n64_recomp_cli.exe";
    if (!fs::exists(p.recomp_cli) && fs::exists(exe_dir / "n64_recomp_cli.exe")) {
        p.recomp_cli = exe_dir / "n64_recomp_cli.exe";
    }
    p.gex64_proj  = p.root_dir / "Gex64_Recomp";
    p.gex3_proj   = p.root_dir / "Gex3_Recomp";
    p.gex64_exe   = p.gex64_proj / "build" / "Release" / "NX2E_Recomp.exe";
    p.gex3_exe    = p.gex3_proj  / "build" / "Release" / "NX3E_Recomp.exe";

    scan_dir_for_roms(p.roms_dir, p);
    scan_dir_for_roms(exe_dir, p);
    scan_dir_for_roms(p.root_dir, p);
    load_recomp_launcher_json(p);
    return p;
}

static void parse_ini_file(const fs::path& ini_path, LauncherSettings& s) {
    std::ifstream in(ini_path);
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        const size_t c = line.find_first_of("#;");
        if (c != std::string::npos) line.erase(c);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = to_lower(line.substr(0, eq));
        std::string v = to_lower(line.substr(eq + 1));
        k.erase(std::remove_if(k.begin(), k.end(), ::isspace), k.end());
        v.erase(std::remove_if(v.begin(), v.end(), ::isspace), v.end());
        if (k == "resolution" && !v.empty()) s.resolution = v;
        else if (k == "res_scale") {
            int val = std::atoi(v.c_str());
            if (val >= 1 && val <= 3) s.res_scale = val;
        } else if (k == "texture_filter" && (v == "n64_3point" || v == "nearest" || v == "auto")) {
            s.texture_filter = v;
        } else if (k == "fullscreen") s.fullscreen = (v == "1" || v == "true");
        else if (k == "aspect_mode") s.aspect_mode = (v == "4:3" || v == "0") ? "4:3" : "widescreen";
        else if (k == "controller_type" && !v.empty()) s.controller_type = v;
        else if (k == "rumble") s.rumble = (v == "1" || v == "true");
    }
}

LauncherSettings load_launcher_settings(const GamePaths& paths) {
    LauncherSettings s;
    parse_ini_file(paths.root_dir / "n64_recomp.ini", s);
    parse_ini_file(paths.gex64_exe.parent_path() / "n64_recomp.ini", s);
    return s;
}

static void write_ini_file(const fs::path& ini_path, const LauncherSettings& s) {
    std::error_code ec;
    fs::create_directories(ini_path.parent_path(), ec);
    std::ofstream out(ini_path);
    if (!out.is_open()) return;
    out << "# Gex PC Recompilation Unified Settings\n"
        << "resolution=" << s.resolution << "\n"
        << "res_scale=" << s.res_scale << "\n"
        << "texture_filter=" << s.texture_filter << "\n"
        << "fullscreen=" << (s.fullscreen ? 1 : 0) << "\n"
        << "aspect_mode=" << s.aspect_mode << "\n"
        << "controller_type=" << s.controller_type << "\n"
        << "rumble=" << (s.rumble ? 1 : 0) << "\n";
}

void save_launcher_settings(const GamePaths& paths, const LauncherSettings& s) {
    write_ini_file(paths.root_dir / "n64_recomp.ini", s);
    write_ini_file(paths.gex64_exe.parent_path() / "n64_recomp.ini", s);
    write_ini_file(paths.gex3_exe.parent_path() / "n64_recomp.ini", s);
    // Keep official format: 1 recomplauncher.json intact
}

static bool run_hidden_cmd(const std::string& cmd) {
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::string full_cmd = "cmd.exe /C \"" + cmd + "\"";
    if (!CreateProcessA(nullptr, full_cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0;
}

bool build_game_from_rom(const GamePaths& paths, const fs::path& rom_path, const fs::path& proj_dir, std::string& out_log) {
    // Stage 1: Build n64_recomp_cli.exe if not already compiled
    fs::path cli_exe = paths.recomp_cli;
    if (!fs::exists(cli_exe) && fs::exists(paths.recomp_proj)) {
        const std::string build_cli = "cmake -S \"" + paths.recomp_proj.string() + "\" -B \"" + (paths.recomp_proj / "build").string() +
                                      "\" && cmake --build \"" + (paths.recomp_proj / "build").string() + "\" --config Release";
        if (!run_hidden_cmd(build_cli)) {
            out_log = "Failed to compile n64_recomp_cli.";
            return false;
        }
        cli_exe = paths.recomp_proj / "build" / "Release" / "n64_recomp_cli.exe";
    }

    // Stage 2: Lift user's ROM into C++ source project if CMakeLists.txt doesn't exist yet
    if (!fs::exists(proj_dir / "CMakeLists.txt")) {
        if (rom_path.empty() || !fs::exists(rom_path)) {
            out_log = "No valid N64 ROM selected.";
            return false;
        }
        if (!fs::exists(cli_exe)) {
            out_log = "n64_recomp_cli.exe not found.";
            return false;
        }
        const std::string lift_cmd = "\"" + cli_exe.string() + "\" \"" + rom_path.string() + "\" \"" + proj_dir.string() + "\"";
        if (!run_hidden_cmd(lift_cmd)) {
            out_log = "ROM static recompilation failed.";
            return false;
        }
    }

    // Stage 3: Compile Release executable via CMake
    const std::string build_game = "cmake -S \"" + proj_dir.string() + "\" -B \"" + (proj_dir / "build").string() +
                                   "\" && cmake --build \"" + (proj_dir / "build").string() + "\" --config Release";
    if (!run_hidden_cmd(build_game)) {
        out_log = "Release executable compilation failed.";
        return false;
    }

    out_log = "Build succeeded!";
    return true;
}

bool launch_game_and_wait(const fs::path& exe_path, const fs::path& rom_path, bool wait_for_exit) {
    if (!fs::exists(exe_path)) return false;
    std::string cmd = "\"" + exe_path.string() + "\"";
    if (!rom_path.empty() && fs::exists(rom_path)) {
        cmd += " \"" + rom_path.string() + "\"";
    }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const std::string work_dir = exe_path.parent_path().string();
    if (!CreateProcessA(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, work_dir.c_str(), &si, &pi)) {
        return false;
    }
    if (wait_for_exit) {
        WaitForSingleObject(pi.hProcess, INFINITE);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}