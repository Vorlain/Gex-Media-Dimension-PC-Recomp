#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
using HWND = void*;
#endif
#include <filesystem>
#include <string>
#include <vector>

struct LauncherSettings {
    std::string resolution = "auto";
    int res_scale = 3;
    std::string texture_filter = "n64_3point";
    bool fullscreen = true;
    std::string aspect_mode = "widescreen";
    std::string controller_type = "auto";
    bool rumble = true;
};

struct GamePaths {
    std::filesystem::path root_dir;
    std::filesystem::path roms_dir;
    std::filesystem::path recomp_proj;
    std::filesystem::path recomp_cli;
    std::filesystem::path gex64_proj;
    std::filesystem::path gex3_proj;
    std::filesystem::path gex64_exe;
    std::filesystem::path gex3_exe;
    std::filesystem::path gex64_rom;
    std::filesystem::path gex3_rom;
};

const std::vector<std::string>& available_resolutions();
void resolve_resolution_dimensions(const std::string& res_str, int& out_w, int& out_h);
std::string detect_n64_cart_code(const std::filesystem::path& rom_path);
bool prompt_user_for_rom(HWND owner, const std::string& expected_code, const char* title, std::filesystem::path& out_rom);
GamePaths detect_game_paths();
LauncherSettings load_launcher_settings(const GamePaths& paths);
void save_launcher_settings(const GamePaths& paths, const LauncherSettings& s);
bool build_game_from_rom(const GamePaths& paths, const std::filesystem::path& rom_path,
                         const std::filesystem::path& proj_dir, std::string& out_log);
bool launch_game_and_wait(const std::filesystem::path& exe_path, const std::filesystem::path& rom_path, bool wait_for_exit);
