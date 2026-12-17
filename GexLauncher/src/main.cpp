#include "launcher_config.hpp"
#include <windows.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <thread>

#pragma comment(linker,"\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

enum ControlId {
    ID_BTN_PLAY_GEX64  = 101,
    ID_BTN_PLAY_GEX3   = 102,
    ID_BTN_BUILD_GEX64 = 103,
    ID_BTN_BUILD_GEX3  = 104,
    ID_CMB_RES         = 201,
    ID_CMB_SCALE       = 202,
    ID_CMB_FILTER      = 203,
    ID_CMB_ASPECT      = 204,
    ID_CMB_CTRL        = 207,
    ID_CHK_FULLSCREEN  = 205,
    ID_CHK_RUMBLE      = 206
};

constexpr UINT WM_BUILD_DONE = WM_APP + 1;

static GamePaths g_paths;
static LauncherSettings g_settings;
static HWND g_cmb_res, g_cmb_scale, g_cmb_filter, g_cmb_aspect, g_cmb_ctrl, g_chk_fs, g_chk_rumble;
static HWND g_btn_play64, g_btn_play3, g_btn_build64, g_btn_build3;
static std::string g_status_banner = "Ready to enter the Media Dimension.";
static std::atomic<bool> g_building{ false };

static HBRUSH g_br_bg   = nullptr;
static HBRUSH g_br_card = nullptr;
static HBRUSH g_br_ctrl = nullptr;

static void draw_round_rect(HDC hdc, RECT r, int rad, COLORREF fill, COLORREF border, int border_w = 2) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, border_w, border);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    RoundRect(hdc, r.left, r.top, r.right, r.bottom, rad, rad);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(br);
    DeleteObject(pen);
}

static void draw_owner_button(const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    RECT r = dis->rcItem;
    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool hover = !disabled && ((dis->itemState & ODS_HOTLIGHT) != 0 || (dis->itemState & ODS_SELECTED) != 0);
    bool pressed = !disabled && ((dis->itemState & ODS_SELECTED) != 0);

    COLORREF fill = RGB(36, 42, 62);
    COLORREF border = RGB(90, 105, 145);
    COLORREF text_col = RGB(240, 245, 255);

    if (disabled) {
        fill = RGB(45, 48, 58);
        border = RGB(75, 80, 95);
        text_col = RGB(140, 145, 160);
    } else if (dis->CtlID == ID_BTN_PLAY_GEX64) {
        fill = pressed ? RGB(28, 130, 52) : hover ? RGB(56, 215, 86) : RGB(40, 178, 68);
        border = RGB(120, 255, 145);
        text_col = RGB(10, 22, 14);
    } else if (dis->CtlID == ID_BTN_PLAY_GEX3) {
        fill = pressed ? RGB(155, 28, 42) : hover ? RGB(230, 58, 76) : RGB(196, 40, 56);
        border = RGB(255, 130, 140);
        text_col = RGB(255, 248, 248);
    } else if (dis->CtlID == ID_BTN_BUILD_GEX64 || dis->CtlID == ID_BTN_BUILD_GEX3) {
        fill = pressed ? RGB(165, 125, 18) : hover ? RGB(245, 198, 42) : RGB(212, 168, 28);
        border = RGB(255, 232, 125);
        text_col = RGB(22, 18, 8);
    }

    draw_round_rect(hdc, r, 10, fill, border, 2);
    char text[128]{};
    GetWindowTextA(dis->hwndItem, text, sizeof(text));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, text_col);
    DrawTextA(hdc, text, -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

static void set_buttons_enabled(bool enabled) {
    EnableWindow(g_btn_play64, enabled);
    EnableWindow(g_btn_play3, enabled);
    EnableWindow(g_btn_build64, enabled);
    EnableWindow(g_btn_build3, enabled);
}

static void read_ui_to_settings() {
    int res_idx = static_cast<int>(SendMessageA(g_cmb_res, CB_GETCURSEL, 0, 0));
    const auto& res_list = available_resolutions();
    if (res_idx >= 0 && res_idx < static_cast<int>(res_list.size())) {
        g_settings.resolution = res_list[res_idx];
    }
    int sc_idx = static_cast<int>(SendMessageA(g_cmb_scale, CB_GETCURSEL, 0, 0));
    g_settings.res_scale = (sc_idx >= 0 && sc_idx <= 2) ? (sc_idx + 1) : 3;

    int flt_idx = static_cast<int>(SendMessageA(g_cmb_filter, CB_GETCURSEL, 0, 0));
    g_settings.texture_filter = (flt_idx == 1) ? "nearest" : (flt_idx == 2) ? "auto" : "n64_3point";

    int asp_idx = static_cast<int>(SendMessageA(g_cmb_aspect, CB_GETCURSEL, 0, 0));
    g_settings.aspect_mode = (asp_idx == 1) ? "4:3" : "widescreen";

    int ctrl_idx = static_cast<int>(SendMessageA(g_cmb_ctrl, CB_GETCURSEL, 0, 0));
    g_settings.controller_type = (ctrl_idx == 1) ? "xbox"
                               : (ctrl_idx == 2) ? "playstation"
                               : (ctrl_idx == 3) ? "nintendo"
                               : (ctrl_idx == 4) ? "keyboard" : "auto";

    g_settings.fullscreen = (SendMessageA(g_chk_fs, BM_GETCHECK, 0, 0) == BST_CHECKED);
    g_settings.rumble = (SendMessageA(g_chk_rumble, BM_GETCHECK, 0, 0) == BST_CHECKED);
    save_launcher_settings(g_paths, g_settings);
}

// target_id: 1 = Gex 64, 2 = Gex 3; auto_launch = true when triggered by PLAY button
static void start_async_build(HWND hwnd, int target_id, bool auto_launch) {
    if (g_building.exchange(true)) return;
    set_buttons_enabled(false);
    g_status_banner = (target_id == 1)
        ? "Building Gex 64: Enter the Gecko (Release) in background..."
        : "Building Gex 3: Deep Cover Gecko (Release) in background...";
    InvalidateRect(hwnd, nullptr, FALSE);

    std::filesystem::path& rom_ref = (target_id == 1) ? g_paths.gex64_rom : g_paths.gex3_rom;
    const std::string exp_code = (target_id == 1) ? "NX2E" : "NX3E";
    const char* dlg_title = (target_id == 1) ? "Select Gex 64: Enter the Gecko ROM (.z64/.n64/.v64)" : "Select Gex 3: Deep Cover Gecko ROM (.z64/.n64/.v64)";
    if (rom_ref.empty() || !std::filesystem::exists(rom_ref)) {
        if (!prompt_user_for_rom(hwnd, exp_code, dlg_title, rom_ref)) {
            g_building = false;
            set_buttons_enabled(true);
            g_status_banner = "ROM selection canceled.";
            InvalidateRect(hwnd, nullptr, FALSE);
            return;
        }
    }
    std::filesystem::path proj = (target_id == 1) ? g_paths.gex64_proj : g_paths.gex3_proj;
    std::filesystem::path rom_copy = rom_ref;
    std::thread([hwnd, rom_copy, proj, target_id, auto_launch]() {
        std::string log;
        bool ok = build_game_from_rom(g_paths, rom_copy, proj, log);
        WPARAM wp = static_cast<WPARAM>((target_id << 8) | (auto_launch ? 2 : 0) | (ok ? 1 : 0));
        PostMessageA(hwnd, WM_BUILD_DONE, wp, 0);
    }).detach();
}
static HFONT g_fnt_title = nullptr;
static HFONT g_fnt_sub   = nullptr;
static HFONT g_fnt_card  = nullptr;
static HFONT g_fnt_body  = nullptr;
static HFONT g_fnt_btn   = nullptr;

static LRESULT CALLBACK LauncherWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_br_bg   = CreateSolidBrush(RGB(14, 16, 26));
            g_br_card = CreateSolidBrush(RGB(22, 26, 42));
            g_br_ctrl = CreateSolidBrush(RGB(30, 35, 56));

            g_fnt_title = CreateFontA(28, 0, 0, 0, FW_HEAVY, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            g_fnt_sub   = CreateFontA(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            g_fnt_card  = CreateFontA(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            g_fnt_body  = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
            g_fnt_btn   = CreateFontA(16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");

            auto make_combo = [&](int id, int x, int y, int w, int h) {
                HWND c = CreateWindowA("COMBOBOX", "", WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                    x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                SendMessageA(c, WM_SETFONT, reinterpret_cast<WPARAM>(g_fnt_body), TRUE);
                return c;
            };

            g_cmb_res = make_combo(ID_CMB_RES, 185, 326, 175, 220);
            const auto& res_list = available_resolutions();
            int sel_res = 0;
            for (size_t i = 0; i < res_list.size(); ++i) {
                std::string label = (res_list[i] == "auto") ? "Auto (Native PC)" : res_list[i];
                SendMessageA(g_cmb_res, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
                if (res_list[i] == g_settings.resolution) sel_res = static_cast<int>(i);
            }
            SendMessageA(g_cmb_res, CB_SETCURSEL, sel_res, 0);

            g_cmb_scale = make_combo(ID_CMB_SCALE, 185, 364, 175, 120);
            SendMessageA(g_cmb_scale, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("1x (320x240 N64)"));
            SendMessageA(g_cmb_scale, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("2x (640x480 Crisp)"));
            SendMessageA(g_cmb_scale, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("3x (960x720 HD)"));
            SendMessageA(g_cmb_scale, CB_SETCURSEL, std::clamp(g_settings.res_scale - 1, 0, 2), 0);

            g_cmb_filter = make_combo(ID_CMB_FILTER, 535, 326, 185, 120);
            SendMessageA(g_cmb_filter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("N64 3-Point Smooth"));
            SendMessageA(g_cmb_filter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Nearest (Sharp Pixel)"));
            SendMessageA(g_cmb_filter, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Auto (Game Default)"));
            int flt_sel = (g_settings.texture_filter == "nearest") ? 1 : (g_settings.texture_filter == "auto") ? 2 : 0;
            SendMessageA(g_cmb_filter, CB_SETCURSEL, flt_sel, 0);

            g_cmb_aspect = make_combo(ID_CMB_ASPECT, 535, 364, 185, 100);
            SendMessageA(g_cmb_aspect, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Widescreen (Unstretched)"));
            SendMessageA(g_cmb_aspect, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("4:3 Pillarboxed"));
            SendMessageA(g_cmb_aspect, CB_SETCURSEL, (g_settings.aspect_mode == "4:3") ? 1 : 0, 0);

            g_cmb_ctrl = make_combo(ID_CMB_CTRL, 185, 402, 225, 160);
            SendMessageA(g_cmb_ctrl, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Auto (All Controllers)"));
            SendMessageA(g_cmb_ctrl, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Xbox / XInput"));
            SendMessageA(g_cmb_ctrl, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("PlayStation (DS4 / DualSense)"));
            SendMessageA(g_cmb_ctrl, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Nintendo (Switch Pro / N64)"));
            SendMessageA(g_cmb_ctrl, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>("Keyboard Only"));
            int ctrl_sel = (g_settings.controller_type == "xbox") ? 1
                         : (g_settings.controller_type == "playstation") ? 2
                         : (g_settings.controller_type == "nintendo") ? 3
                         : (g_settings.controller_type == "keyboard") ? 4 : 0;
            SendMessageA(g_cmb_ctrl, CB_SETCURSEL, ctrl_sel, 0);

            g_chk_fs = CreateWindowA("BUTTON", "Borderless Fullscreen (Alt+Enter)", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                46, 442, 270, 24, hwnd, reinterpret_cast<HMENU>(ID_CHK_FULLSCREEN), nullptr, nullptr);
            SetWindowTheme(g_chk_fs, L"", L"");
            SendMessageA(g_chk_fs, WM_SETFONT, reinterpret_cast<WPARAM>(g_fnt_body), TRUE);
            SendMessageA(g_chk_fs, BM_SETCHECK, g_settings.fullscreen ? BST_CHECKED : BST_UNCHECKED, 0);

            g_chk_rumble = CreateWindowA("BUTTON", "XInput Rumble Pak Vibration", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                392, 442, 270, 24, hwnd, reinterpret_cast<HMENU>(ID_CHK_RUMBLE), nullptr, nullptr);
            SetWindowTheme(g_chk_rumble, L"", L"");
            SendMessageA(g_chk_rumble, WM_SETFONT, reinterpret_cast<WPARAM>(g_fnt_body), TRUE);
            SendMessageA(g_chk_rumble, BM_SETCHECK, g_settings.rumble ? BST_CHECKED : BST_UNCHECKED, 0);

            auto make_btn = [&](const char* txt, int id, int x, int y, int w, int h) {
                HWND b = CreateWindowA("BUTTON", txt, WS_CHILD | WS_VISIBLE | BS_OWNERDRAW,
                    x, y, w, h, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
                SendMessageA(b, WM_SETFONT, reinterpret_cast<WPARAM>(g_fnt_btn), TRUE);
                return b;
            };

            g_btn_play64  = make_btn("PLAY GEX 64",  ID_BTN_PLAY_GEX64,  48,  218, 178, 40);
            g_btn_build64 = make_btn("BUILD GEX 64", ID_BTN_BUILD_GEX64, 234, 218, 118, 40);

            g_btn_play3   = make_btn("PLAY GEX 3",   ID_BTN_PLAY_GEX3,   408, 218, 178, 40);
            g_btn_build3  = make_btn("BUILD GEX 3",  ID_BTN_BUILD_GEX3,  594, 218, 118, 40);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC hdc = reinterpret_cast<HDC>(wp);
            SetTextColor(hdc, RGB(220, 228, 248));
            SetBkColor(hdc, RGB(22, 26, 42));
            return reinterpret_cast<INT_PTR>(g_br_card);
        }
        case WM_DRAWITEM:
            draw_owner_button(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            RECT client{};
            GetClientRect(hwnd, &client);

            FillRect(hdc, &client, g_br_bg);

            HPEN scan_pen = CreatePen(PS_SOLID, 1, RGB(18, 21, 34));
            HGDIOBJ old_pen = SelectObject(hdc, scan_pen);
            for (int y = 0; y < client.bottom; y += 4) {
                MoveToEx(hdc, 0, y, nullptr);
                LineTo(hdc, client.right, y);
            }
            SelectObject(hdc, old_pen);
            DeleteObject(scan_pen);

            SetBkMode(hdc, TRANSPARENT);

            SelectObject(hdc, g_fnt_title);
            SetTextColor(hdc, RGB(64, 232, 96));
            RECT r_title{ 28, 16, 515, 50 };
            DrawTextA(hdc, "GEX: THE MEDIA DIMENSION COLLECTION", -1, &r_title, DT_LEFT | DT_SINGLELINE);

            SelectObject(hdc, g_fnt_btn);
            SetTextColor(hdc, RGB(64, 232, 96));
            RECT r_esc_hint{ 515, 22, 732, 48 };
            DrawTextA(hdc, "HIT ESC IN GAME TO EXIT GAME", -1, &r_esc_hint, DT_RIGHT | DT_SINGLELINE);

            SelectObject(hdc, g_fnt_sub);
            SetTextColor(hdc, RGB(245, 200, 56));
            RECT r_sub{ 30, 50, 730, 72 };
            DrawTextA(hdc, g_status_banner.c_str(), -1, &r_sub, DT_LEFT | DT_SINGLELINE);

            draw_round_rect(hdc, { 28, 84, 372, 276 }, 16, RGB(20, 28, 34), RGB(52, 215, 88), 2);
            SelectObject(hdc, g_fnt_card);
            SetTextColor(hdc, RGB(85, 245, 115));
            RECT r_c1_t{ 48, 100, 352, 128 };
            DrawTextA(hdc, "GEX 64: ENTER THE GECKO", -1, &r_c1_t, DT_LEFT | DT_SINGLELINE);

            SelectObject(hdc, g_fnt_body);
            SetTextColor(hdc, RGB(185, 215, 195));
            RECT r_c1_d{ 48, 134, 352, 206 };
            bool g64_ok = std::filesystem::exists(g_paths.gex64_exe);
            std::string g64_info = std::string("Native N64 Static Recompilation\n") +
                (g64_ok ? "Status: READY (NX2E_Recomp.exe)\n" : "Status: NEEDS BUILD (Click BUILD GEX 64)\n") +
                "Hotkeys: F5 Scale | F6 Filter | F7 Aspect";
            DrawTextA(hdc, g64_info.c_str(), -1, &r_c1_d, DT_LEFT | DT_WORDBREAK);

            draw_round_rect(hdc, { 388, 84, 732, 276 }, 16, RGB(32, 20, 30), RGB(230, 62, 82), 2);
            SelectObject(hdc, g_fnt_card);
            SetTextColor(hdc, RGB(255, 105, 120));
            RECT r_c2_t{ 408, 100, 712, 128 };
            DrawTextA(hdc, "GEX 3: DEEP COVER GECKO", -1, &r_c2_t, DT_LEFT | DT_SINGLELINE);

            SelectObject(hdc, g_fnt_body);
            SetTextColor(hdc, RGB(225, 195, 202));
            RECT r_c2_d{ 408, 134, 712, 206 };
            bool g3_ok = std::filesystem::exists(g_paths.gex3_exe);
            std::string g3_info = std::string("Native N64 Static Recompilation\n") +
                (g3_ok ? "Status: READY (NX3E_Recomp.exe)\n" : "Status: NEEDS BUILD (Click BUILD GEX 3)\n") +
                "Controller Pak + Rumble Pak Enabled";
            DrawTextA(hdc, g3_info.c_str(), -1, &r_c2_d, DT_LEFT | DT_WORDBREAK);

            draw_round_rect(hdc, { 28, 290, 732, 480 }, 16, RGB(22, 26, 42), RGB(75, 92, 138), 2);
            SelectObject(hdc, g_fnt_sub);
            SetTextColor(hdc, RGB(140, 175, 255));
            RECT r_set_hdr{ 46, 298, 450, 318 };
            DrawTextA(hdc, "GRAPHICS & CONTROLLER SETTINGS (n64_recomp.ini)", -1, &r_set_hdr, DT_LEFT | DT_SINGLELINE | DT_NOPREFIX);

            SelectObject(hdc, g_fnt_body);
            SetTextColor(hdc, RGB(215, 224, 245));
            RECT l1{ 46, 330, 180, 352 }; DrawTextA(hdc, "Display Resolution:", -1, &l1, DT_LEFT | DT_SINGLELINE);
            RECT l2{ 46, 368, 180, 390 }; DrawTextA(hdc, "Internal Scale:", -1, &l2, DT_LEFT | DT_SINGLELINE);
            RECT l3{ 392, 330, 530, 352 }; DrawTextA(hdc, "Texture Smoothing:", -1, &l3, DT_LEFT | DT_SINGLELINE);
            RECT l4{ 392, 368, 530, 390 }; DrawTextA(hdc, "Aspect Ratio:", -1, &l4, DT_LEFT | DT_SINGLELINE);
            RECT l5{ 46, 406, 180, 428 }; DrawTextA(hdc, "Controller Type:", -1, &l5, DT_LEFT | DT_SINGLELINE);

            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_BUILD_DONE: {
            g_building = false;
            set_buttons_enabled(true);
            int target_id    = static_cast<int>((wp >> 8) & 0xFF);
            bool auto_launch = ((wp & 2) != 0);
            bool ok          = ((wp & 1) != 0);

            if (ok) {
                g_status_banner = (target_id == 1)
                    ? "Gex 64 Release build succeeded!"
                    : "Gex 3 Release build succeeded!";
                InvalidateRect(hwnd, nullptr, FALSE);
                if (auto_launch) {
                    ShowWindow(hwnd, SW_HIDE);
                    if (target_id == 1) launch_game_and_wait(g_paths.gex64_exe, g_paths.gex64_rom, true);
                    else                launch_game_and_wait(g_paths.gex3_exe,  g_paths.gex3_rom,  true);
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
            } else {
                g_status_banner = (target_id == 1) ? "Gex 64 build failed." : "Gex 3 build failed.";
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == ID_BTN_PLAY_GEX64) {
                read_ui_to_settings();
                if (!std::filesystem::exists(g_paths.gex64_exe)) {
                    start_async_build(hwnd, 1, true);
                } else {
                    if (g_paths.gex64_rom.empty() || !std::filesystem::exists(g_paths.gex64_rom)) {
                        if (!prompt_user_for_rom(hwnd, "NX2E", "Select Gex 64: Enter the Gecko ROM (.z64/.n64/.v64)", g_paths.gex64_rom)) return 0;
                        save_launcher_settings(g_paths, g_settings);
                    }
                    ShowWindow(hwnd, SW_HIDE);
                    launch_game_and_wait(g_paths.gex64_exe, g_paths.gex64_rom, true);
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
            } else if (id == ID_BTN_PLAY_GEX3) {
                read_ui_to_settings();
                if (!std::filesystem::exists(g_paths.gex3_exe)) {
                    start_async_build(hwnd, 2, true);
                } else {
                    if (g_paths.gex3_rom.empty() || !std::filesystem::exists(g_paths.gex3_rom)) {
                        if (!prompt_user_for_rom(hwnd, "NX3E", "Select Gex 3: Deep Cover Gecko ROM (.z64/.n64/.v64)", g_paths.gex3_rom)) return 0;
                        save_launcher_settings(g_paths, g_settings);
                    }
                    ShowWindow(hwnd, SW_HIDE);
                    launch_game_and_wait(g_paths.gex3_exe, g_paths.gex3_rom, true);
                    ShowWindow(hwnd, SW_RESTORE);
                    SetForegroundWindow(hwnd);
                }
            } else if (id == ID_BTN_BUILD_GEX64) {
                read_ui_to_settings();
                start_async_build(hwnd, 1, false);
            } else if (id == ID_BTN_BUILD_GEX3) {
                read_ui_to_settings();
                start_async_build(hwnd, 2, false);
            }
            return 0;
        }
        case WM_DESTROY:
            read_ui_to_settings();
            DeleteObject(g_br_bg);
            DeleteObject(g_br_card);
            DeleteObject(g_br_ctrl);
            DeleteObject(g_fnt_title);
            DeleteObject(g_fnt_sub);
            DeleteObject(g_fnt_card);
            DeleteObject(g_fnt_body);
            DeleteObject(g_fnt_btn);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE, LPSTR, int nCmdShow) {
    InitCommonControls();
    g_paths = detect_game_paths();
    g_settings = load_launcher_settings(g_paths);

    WNDCLASSA wc{};
    wc.lpfnWndProc = LauncherWndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = "GexMediaDimensionCustomLauncher";
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rc{ 0, 0, 760, 502 };
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRect(&rc, style, FALSE);

    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "Gex: The Media Dimension Collection",
        style, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
        nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageA(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}