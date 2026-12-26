#include <algorithm>
#include "n64_runtime/win32_display.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <fstream>
#include <new>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include <xinput.h>
#include <hidusage.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace {
using FnXInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using FnXInputSetState = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);
HMODULE get_xinput_mod() {
    static HMODULE mod = []() -> HMODULE {
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        if (!m) m = LoadLibraryA("xinput1_3.dll");
        return m;
    }();
    return mod;
}
FnXInputGetState get_xinput_fn() {
    static FnXInputGetState fn = []() -> FnXInputGetState {
        HMODULE mod = get_xinput_mod();
        return mod ? reinterpret_cast<FnXInputGetState>(GetProcAddress(mod, "XInputGetState")) : nullptr;
    }();
    return fn;
}
FnXInputSetState get_xinput_set_fn() {
    static FnXInputSetState fn = []() -> FnXInputSetState {
        HMODULE mod = get_xinput_mod();
        return mod ? reinterpret_cast<FnXInputSetState>(GetProcAddress(mod, "XInputSetState")) : nullptr;
    }();
    return fn;
}

bool poll_xinput_port0(XINPUT_STATE& out_state) {
    auto fn = get_xinput_fn();
    if (!fn) return false;
    for (DWORD port = 0; port < 4; ++port) {
        if (fn(port, &out_state) == ERROR_SUCCESS) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Native HID gamepad support via Raw Input (Windows HID parser, hid.lib).
// Handles DualShock 4 / DualSense, Switch Pro, N64 NSO controller, and any
// generic HID gamepad or joystick.
// ---------------------------------------------------------------------------
constexpr USAGE kHidGenericPage = 0x01;
constexpr USAGE kHidButtonPage = 0x09;
constexpr USAGE kHidUsageX = 0x30;
constexpr USAGE kHidUsageY = 0x31;
constexpr USAGE kHidUsageZ = 0x32;
constexpr USAGE kHidUsageRx = 0x33;
constexpr USAGE kHidUsageRy = 0x34;
constexpr USAGE kHidUsageRz = 0x35;
constexpr USAGE kHidUsageHatSwitch = 0x39;

struct HidGamepadState {
    uint16_t buttons = 0;
    int stick_x = 0;
    int stick_y = 0;
};

HidGamepadState g_hid_pad;

struct HidDevice {
    uint16_t vendor_id = 0;
    uint16_t product_id = 0;
    std::vector<uint8_t> preparsed;
    HIDP_CAPS caps{};
    std::vector<HIDP_BUTTON_CAPS> button_caps;
    std::vector<HIDP_VALUE_CAPS> value_caps;
};

std::unordered_map<HANDLE, HidDevice> g_hid_devices;

PHIDP_PREPARSED_DATA hid_preparsed(const HidDevice& dev) {
    return reinterpret_cast<PHIDP_PREPARSED_DATA>(const_cast<uint8_t*>(dev.preparsed.data()));
}

const HIDP_VALUE_CAPS* hid_find_value_cap(const HidDevice& dev, uint8_t report_id, USAGE usage) {
    for (const auto& c : dev.value_caps) {
        if (c.UsagePage != kHidGenericPage) continue;
        if (c.ReportID != 0 && c.ReportID != report_id) continue;
        if (c.IsRange) {
            if (usage < c.Range.UsageMin || usage > c.Range.UsageMax) continue;
        } else {
            if (c.NotRange.Usage != usage) continue;
        }
        return &c;
    }
    return nullptr;
}

bool hid_report_supported(const HidDevice& dev, uint8_t report_id) {
    bool has_numbered = false;
    for (const auto& c : dev.button_caps) {
        if (c.ReportID == 0) continue;
        has_numbered = true;
        if (c.ReportID == report_id) return true;
    }
    for (const auto& c : dev.value_caps) {
        if (c.UsagePage != kHidGenericPage) continue;
        if (c.ReportID == 0) continue;
        has_numbered = true;
        if (c.ReportID == report_id) return true;
    }
    return !has_numbered;
}

bool hid_report_has_buttons(const HidDevice& dev, uint8_t report_id) {
    for (const auto& c : dev.button_caps) {
        if (c.ReportID == report_id || c.ReportID == 0) return true;
    }
    return false;
}

// Read an axis and normalize to [-1, 1]. Uses HidP_GetScaledUsageValue (physical
// range when declared) and falls back to HidP_GetUsageValue (logical range).
bool hid_read_axis(const HidDevice& dev, const uint8_t* report, uint32_t report_len, uint8_t report_id, USAGE usage, float& out) {
    const HIDP_VALUE_CAPS* cap = hid_find_value_cap(dev, report_id, usage);
    const USHORT link = cap ? cap->LinkCollection : 0;
    PHIDP_PREPARSED_DATA pp = hid_preparsed(dev);
    char* rep = reinterpret_cast<char*>(const_cast<uint8_t*>(report));
    LONG value = 0;
    LONG vmin = 0, vmax = 0;
    NTSTATUS st = HidP_GetScaledUsageValue(HidP_Input, kHidGenericPage, link, usage, &value, pp, rep, report_len);
    if (st == HIDP_STATUS_SUCCESS) {
        if (cap && cap->PhysicalMax > cap->PhysicalMin) {
            vmin = cap->PhysicalMin; vmax = cap->PhysicalMax;
        } else if (cap && cap->LogicalMax > cap->LogicalMin) {
            vmin = cap->LogicalMin; vmax = cap->LogicalMax;
        }
    } else {
        ULONG raw = 0;
        st = HidP_GetUsageValue(HidP_Input, kHidGenericPage, link, usage, &raw, pp, rep, report_len);
        if (st != HIDP_STATUS_SUCCESS) return false;
        value = static_cast<LONG>(raw);
        if (cap && cap->LogicalMax > cap->LogicalMin) {
            vmin = cap->LogicalMin; vmax = cap->LogicalMax;
        }
    }
    if (vmax <= vmin && cap && cap->LogicalMin == 0 && cap->LogicalMax < 0 &&
        cap->BitSize > 0 && cap->BitSize <= 16) {
        // Xbox controllers declare unsigned 16-bit axes whose maximum (0xFFFF) is
        // sign-extended to -1. Rebuild the real range from the field size instead of
        // guessing it from the current value, which misreads positions near zero.
        vmin = 0;
        vmax = (LONG(1) << cap->BitSize) - 1;
    }
    if (vmax <= vmin) {
        if (value >= -127 && value <= 127 && value != 0) { vmin = -127; vmax = 127; }
        else if (value >= 0 && value <= 255) { vmin = 0; vmax = 255; }
        else if (value >= 0 && value <= 65535) { vmin = 0; vmax = 65535; }
        else { vmin = -32768; vmax = 32767; }
    }
    const float center = 0.5f * (float(vmin) + float(vmax));
    const float half = 0.5f * (float(vmax) - float(vmin));
    if (half <= 0.0f) return false;
    out = std::clamp((float(value) - center) / half, -1.0f, 1.0f);
    return true;
}

// Hat switch direction 0..7 (0 = up, clockwise), or -1 when centered/released.
int hid_read_hat(const HidDevice& dev, const uint8_t* report, uint32_t report_len, uint8_t report_id) {
    const HIDP_VALUE_CAPS* cap = hid_find_value_cap(dev, report_id, kHidUsageHatSwitch);
    const USHORT link = cap ? cap->LinkCollection : 0;
    PHIDP_PREPARSED_DATA pp = hid_preparsed(dev);
    char* rep = reinterpret_cast<char*>(const_cast<uint8_t*>(report));
    LONG value = 0;
    NTSTATUS st = HidP_GetScaledUsageValue(HidP_Input, kHidGenericPage, link, kHidUsageHatSwitch, &value, pp, rep, report_len);
    if (st == HIDP_STATUS_NULL) return -1;
    if (st != HIDP_STATUS_SUCCESS) {
        ULONG raw = 0;
        st = HidP_GetUsageValue(HidP_Input, kHidGenericPage, link, kHidUsageHatSwitch, &raw, pp, rep, report_len);
        if (st != HIDP_STATUS_SUCCESS) return -1;
        value = static_cast<LONG>(raw);
    }
    if (value < 0) return -1;
    if (value <= 7) return int(value);
    // Physical range in degrees (usually 0..315 for an 8-way hat).
    const LONG pmin = cap ? cap->PhysicalMin : 0;
    const LONG pmax = cap ? cap->PhysicalMax : 315;
    if (value == 8) return -1;
    if (value >= 8 && value <= 360) {
        if (pmax > pmin) {
            if (value == pmax && pmax == 315) return 7;
            if (pmax == 360) return int(((value * 8 + 180) / 360) % 8);
            const LONG span = pmax - pmin;
            const int dir = int(((value - pmin) * 8 + span / 2) / span) % 8;
            if (dir >= 0 && dir < 8) return dir;
        }
        if (value % 45 == 0 && value / 45 <= 7) return int(value / 45);
    }
    return -1;
}

uint16_t hid_hat_to_dpad(int hat) {
    switch (hat) {
        case 0: return 0x0800u;                            // Up
        case 1: return 0x0800u | 0x0100u;                  // Up-Right
        case 2: return 0x0100u;                            // Right
        case 3: return 0x0400u | 0x0100u;                  // Down-Right
        case 4: return 0x0400u;                            // Down
        case 5: return 0x0400u | 0x0200u;                  // Down-Left
        case 6: return 0x0200u;                            // Left
        case 7: return 0x0800u | 0x0200u;                  // Up-Left
        default: return 0;
    }
}

HidDevice& hid_get_device(HANDLE handle) {
    auto it = g_hid_devices.find(handle);
    if (it != g_hid_devices.end()) return it->second;
    HidDevice dev;
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof(info);
    UINT info_size = sizeof(info);
    if (GetRawInputDeviceInfoA(handle, RIDI_DEVICEINFO, &info, &info_size) != UINT(-1) && info.dwType == RIM_TYPEHID) {
        dev.vendor_id = static_cast<uint16_t>(info.hid.dwVendorId);
        dev.product_id = static_cast<uint16_t>(info.hid.dwProductId);
    }
    UINT pp_size = 0;
    if (GetRawInputDeviceInfoA(handle, RIDI_PREPARSEDDATA, nullptr, &pp_size) != UINT(-1) && pp_size > 0) {
        dev.preparsed.resize(pp_size);
        if (GetRawInputDeviceInfoA(handle, RIDI_PREPARSEDDATA, dev.preparsed.data(), &pp_size) == UINT(-1)) {
            dev.preparsed.clear();
        } else {
            dev.preparsed.resize(pp_size);
            PHIDP_PREPARSED_DATA pp = hid_preparsed(dev);
            if (dev.preparsed.size() >= sizeof(HIDP_CAPS) && HidP_GetCaps(pp, &dev.caps) == HIDP_STATUS_SUCCESS) {
                USHORT count = 0;
                HidP_GetButtonCaps(HidP_Input, nullptr, &count, pp);
                if (count > 0) {
                    dev.button_caps.resize(count);
                    if (HidP_GetButtonCaps(HidP_Input, dev.button_caps.data(), &count, pp) != HIDP_STATUS_SUCCESS) dev.button_caps.clear();
                    else dev.button_caps.resize(count);
                }
                count = 0;
                HidP_GetValueCaps(HidP_Input, nullptr, &count, pp);
                if (count > 0) {
                    dev.value_caps.resize(count);
                    if (HidP_GetValueCaps(HidP_Input, dev.value_caps.data(), &count, pp) != HIDP_STATUS_SUCCESS) dev.value_caps.clear();
                    else dev.value_caps.resize(count);
                }
            }
        }
    }
    auto [ins, ok] = g_hid_devices.emplace(handle, std::move(dev));
    return ins->second;
}

void hid_parse_report(HidDevice& dev, const uint8_t* report, uint32_t report_len) {
    if (dev.preparsed.empty() || report_len == 0) return;
    const uint8_t report_id = report[0];
    if (!hid_report_supported(dev, report_id)) return;
    PHIDP_PREPARSED_DATA pp = hid_preparsed(dev);
    char* rep = reinterpret_cast<char*>(const_cast<uint8_t*>(report));
    bool parsed = false;
    bool pressed[64] = {};
    if (hid_report_has_buttons(dev, report_id)) {
        USAGE usages[128];
        ULONG usage_count = 128;
        if (HidP_GetUsages(HidP_Input, kHidButtonPage, 0, usages, &usage_count, pp, rep, report_len) == HIDP_STATUS_SUCCESS) {
            parsed = true;
            for (ULONG i = 0; i < usage_count; ++i) {
                if (usages[i] < 64) pressed[usages[i]] = true;
            }
        }
    }
    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
    const bool has_lx = hid_read_axis(dev, report, report_len, report_id, kHidUsageX, lx);
    const bool has_ly = hid_read_axis(dev, report, report_len, report_id, kHidUsageY, ly);
    const bool has_rx = hid_read_axis(dev, report, report_len, report_id, kHidUsageZ, rx) ||
                        hid_read_axis(dev, report, report_len, report_id, kHidUsageRx, rx);
    const bool has_ry = hid_read_axis(dev, report, report_len, report_id, kHidUsageRz, ry) ||
                        hid_read_axis(dev, report, report_len, report_id, kHidUsageRy, ry);
    if (has_lx || has_ly || has_rx || has_ry) parsed = true;
    if (!parsed) return;
    const int hat = hid_read_hat(dev, report, report_len, report_id);
    const auto btn = [&](int usage) { return usage > 0 && usage < 64 && pressed[usage]; };

    uint16_t buttons = 0;
    const bool sony = dev.vendor_id == 0x054C &&
        (dev.product_id == 0x05C4 || dev.product_id == 0x09CC || dev.product_id == 0x0CE6 || dev.product_id == 0x0DF2);
    const bool switch_pro = dev.vendor_id == 0x057E && dev.product_id == 0x2009;
    const bool n64_nso = dev.vendor_id == 0x057E && dev.product_id == 0x2019;
    if (sony) {
        // DualShock 4 / DualSense: Cross=A, Square=B, L1/L2=Z, R1=R, R2=L,
        // Triangle=C-Up, Circle=C-Down, Options=START.
        if (btn(2)) buttons |= 0x8000u;
        if (btn(1)) buttons |= 0x4000u;
        if (btn(5) || btn(7)) buttons |= 0x2000u;
        if (btn(6)) buttons |= 0x0010u;
        if (btn(8)) buttons |= 0x0020u;
        if (btn(4)) buttons |= 0x0008u;
        if (btn(3)) buttons |= 0x0004u;
        if (btn(10)) buttons |= 0x1000u;
    } else if (switch_pro) {
        // Switch Pro: B(1)=A, Y(3)=B, L/ZL(5,7)=Z, R(6)=R, ZR(8)=L,
        // X(4)=C-Up, A(2)=C-Down, +(10)=START.
        if (btn(1)) buttons |= 0x8000u;
        if (btn(3)) buttons |= 0x4000u;
        if (btn(5) || btn(7)) buttons |= 0x2000u;
        if (btn(6)) buttons |= 0x0010u;
        if (btn(8)) buttons |= 0x0020u;
        if (btn(4)) buttons |= 0x0008u;
        if (btn(2)) buttons |= 0x0004u;
        if (btn(10)) buttons |= 0x1000u;
    } else if (n64_nso) {
        // N64 NSO controller: direct 1:1 N64 mapping.
        if (btn(2)) buttons |= 0x8000u;  // A
        if (btn(1)) buttons |= 0x4000u;  // B
        if (btn(7)) buttons |= 0x2000u;  // Z
        if (btn(5)) buttons |= 0x0020u;  // L
        if (btn(6)) buttons |= 0x0010u;  // R
        if (btn(3)) buttons |= 0x0008u;  // C-Up
        if (btn(8)) buttons |= 0x0004u;  // C-Down
        if (btn(4)) buttons |= 0x0002u;  // C-Left
        if (btn(9)) buttons |= 0x0001u;  // C-Right
        if (btn(10)) buttons |= 0x1000u; // START
    } else {
        // Generic HID gamepad fallback.
        if (btn(1)) buttons |= 0x8000u;
        if (btn(2)) buttons |= 0x4000u;
        if (btn(5) || btn(7)) buttons |= 0x2000u;
        if (btn(6)) buttons |= 0x0010u;
        if (btn(3)) buttons |= 0x0004u;
        if (btn(4)) buttons |= 0x0008u;
        if (btn(10)) buttons |= 0x1000u;
    }
    buttons |= hid_hat_to_dpad(hat);

    // Right stick (Z/Rz or Rx/Ry) -> C-buttons (flipped for modern camera orbit).
    if (has_rx) {
        if (rx < -0.5f) buttons |= 0x0001u;      // Stick Left -> C-Right
        else if (rx > 0.5f) buttons |= 0x0002u;  // Stick Right -> C-Left
    }
    if (has_ry) {
        if (ry < -0.5f) buttons |= 0x0008u;      // C-Up (HID Y grows downward)
        else if (ry > 0.5f) buttons |= 0x0004u;  // C-Down
    }

    int sx = 0, sy = 0;
    if (has_lx) {
        float v = lx;
        if (std::fabs(v) < 0.15f) v = 0.0f;
        sx = int(std::lround(v * 80.0f));
    }
    if (has_ly) {
        float v = -ly; // HID Y grows downward; N64 stick Y is positive upward.
        if (std::fabs(v) < 0.15f) v = 0.0f;
        sy = int(std::lround(v * 80.0f));
    }
    g_hid_pad.buttons = buttons;
    g_hid_pad.stick_x = std::clamp(sx, -80, 80);
    g_hid_pad.stick_y = std::clamp(sy, -80, 80);
}

void hid_process_raw_input(LPARAM lp) {
    if (!lp) return;
    UINT size = 0;
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) return;
    alignas(RAWINPUT) uint8_t stack_buffer[512];
    std::vector<uint8_t> heap_buffer;
    uint8_t* data = stack_buffer;
    if (size > sizeof(stack_buffer)) {
        heap_buffer.resize(size);
        data = heap_buffer.data();
    }
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, data, &size, sizeof(RAWINPUTHEADER)) != size) return;
    const RAWINPUT* raw = reinterpret_cast<const RAWINPUT*>(data);
    if (raw->header.dwType != RIM_TYPEHID) return;
    const uint32_t report_size = raw->data.hid.dwSizeHid;
    const uint32_t report_count = raw->data.hid.dwCount;
    if (report_size == 0 || report_count == 0) return;
    HidDevice& dev = hid_get_device(raw->header.hDevice);
    if (dev.preparsed.empty()) return;
    const uint8_t* report = raw->data.hid.bRawData;
    for (uint32_t i = 0; i < report_count; ++i, report += report_size) {
        hid_parse_report(dev, report, report_size);
    }
}
} // namespace

namespace n64_rt {

struct D3D11Presenter {
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain> swap_chain;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11RasterizerState> raster;
    int tex_w = 0, tex_h = 0;
    int bb_w = 0, bb_h = 0;

    bool init(HWND hwnd) {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const UINT init_w = static_cast<UINT>(std::max<LONG>(1, rc.right - rc.left));
        const UINT init_h = static_cast<UINT>(std::max<LONG>(1, rc.bottom - rc.top));

        DXGI_SWAP_CHAIN_DESC scd{};
        scd.BufferCount = 2;
        scd.BufferDesc.Width = init_w;
        scd.BufferDesc.Height = init_h;
        scd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        scd.OutputWindow = hwnd;
        scd.SampleDesc.Count = 1;
        scd.SampleDesc.Quality = 0;
        scd.Windowed = TRUE;
        scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        scd.Flags = 0;

        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL got{};
        HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
            levels, static_cast<UINT>(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION, &scd,
            swap_chain.GetAddressOf(), device.GetAddressOf(), &got, context.GetAddressOf());
        if (FAILED(hr)) {
            swap_chain.Reset(); device.Reset(); context.Reset();
            D3D_FEATURE_LEVEL levels2[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
            hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                levels2, static_cast<UINT>(sizeof(levels2) / sizeof(levels2[0])), D3D11_SDK_VERSION, &scd,
                swap_chain.GetAddressOf(), device.GetAddressOf(), &got, context.GetAddressOf());
        }
        if (FAILED(hr)) {
            // Fall back to the classic swap effect if flip model is unavailable.
            swap_chain.Reset(); device.Reset(); context.Reset();
            scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                levels, static_cast<UINT>(sizeof(levels) / sizeof(levels[0])), D3D11_SDK_VERSION, &scd,
                swap_chain.GetAddressOf(), device.GetAddressOf(), &got, context.GetAddressOf());
            if (FAILED(hr)) {
                swap_chain.Reset(); device.Reset(); context.Reset();
                hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                    levels + 1, static_cast<UINT>(sizeof(levels) / sizeof(levels[0]) - 1), D3D11_SDK_VERSION, &scd,
                    swap_chain.GetAddressOf(), device.GetAddressOf(), &got, context.GetAddressOf());
            }
        }
        if (FAILED(hr)) return false;

        // Handle Alt+Enter ourselves; prevent DXGI from toggling exclusive fullscreen.
        ComPtr<IDXGIDevice> dxgi_dev;
        if (SUCCEEDED(device.As(&dxgi_dev))) {
            ComPtr<IDXGIAdapter> adapter;
            if (SUCCEEDED(dxgi_dev->GetAdapter(adapter.GetAddressOf()))) {
                ComPtr<IDXGIFactory> factory;
                if (SUCCEEDED(adapter->GetParent(__uuidof(IDXGIFactory), reinterpret_cast<void**>(factory.GetAddressOf())))) {
                    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
                }
            }
        }

        static const char kVSSource[] = R"(
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID) {
    VSOut o;
    o.pos = float4((id & 1) ? 1.0 : -1.0, (id & 2) ? -1.0 : 1.0, 0.0, 1.0);
    o.uv = float2((id & 1) ? 1.0 : 0.0, (id & 2) ? 1.0 : 0.0);
    return o;
}
)";
        static const char kPSSource[] = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };
float4 PSMain(VSOut i) : SV_Target { return tex.Sample(samp, i.uv); }
)";
        ComPtr<ID3DBlob> vs_blob, ps_blob, errors;
        const UINT compile_flags = D3DCOMPILE_OPTIMIZATION_LEVEL3;
        if (FAILED(D3DCompile(kVSSource, sizeof(kVSSource) - 1, "vs", nullptr, nullptr, "VSMain", "vs_4_0", compile_flags, 0, vs_blob.GetAddressOf(), errors.GetAddressOf()))) return false;
        if (FAILED(D3DCompile(kPSSource, sizeof(kPSSource) - 1, "ps", nullptr, nullptr, "PSMain", "ps_4_0", compile_flags, 0, ps_blob.GetAddressOf(), errors.GetAddressOf()))) return false;
        if (FAILED(device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs.GetAddressOf()))) return false;
        if (FAILED(device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps.GetAddressOf()))) return false;

        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sd.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(device->CreateSamplerState(&sd, sampler.GetAddressOf()))) return false;

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.DepthClipEnable = FALSE;
        rd.MultisampleEnable = FALSE;
        rd.AntialiasedLineEnable = FALSE;
        if (FAILED(device->CreateRasterizerState(&rd, raster.GetAddressOf()))) return false;
        return ensure_backbuffer(hwnd);
    }

    bool ensure_backbuffer(HWND hwnd) {
        RECT rc{};
        if (!GetClientRect(hwnd, &rc)) return false;
        const int cw = rc.right - rc.left, ch = rc.bottom - rc.top;
        if (cw <= 0 || ch <= 0) return false;
        if (rtv && bb_w == cw && bb_h == ch) return true;
        ID3D11RenderTargetView* null_rtv = nullptr;
        context->OMSetRenderTargets(1, &null_rtv, nullptr);
        rtv.Reset();
        if (FAILED(swap_chain->ResizeBuffers(0, static_cast<UINT>(cw), static_cast<UINT>(ch), DXGI_FORMAT_UNKNOWN, 0))) return false;
        ComPtr<ID3D11Texture2D> back;
        if (FAILED(swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(back.GetAddressOf())))) return false;
        if (FAILED(device->CreateRenderTargetView(back.Get(), nullptr, rtv.GetAddressOf()))) return false;
        bb_w = cw; bb_h = ch;
        return true;
    }

    bool ensure_texture(int w, int h) {
        if (tex && srv && tex_w == w && tex_h == h) return true;
        srv.Reset(); tex.Reset();
        D3D11_TEXTURE2D_DESC td{};
        td.Width = static_cast<UINT>(w);
        td.Height = static_cast<UINT>(h);
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateTexture2D(&td, nullptr, tex.GetAddressOf()))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = td.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device->CreateShaderResourceView(tex.Get(), &sd, srv.GetAddressOf()))) return false;
        tex_w = w; tex_h = h;
        return true;
    }

    bool render_srv(HWND hwnd, ID3D11ShaderResourceView* in_srv, int dx, int dy, int dw, int dh) {
        if (!device || !context || !swap_chain || !in_srv) return false;
        if (!ensure_backbuffer(hwnd)) return false;

        ID3D11RenderTargetView* rtv_raw = rtv.Get();
        context->OMSetRenderTargets(1, &rtv_raw, nullptr);
        const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        context->ClearRenderTargetView(rtv_raw, clear);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = float(dx); vp.TopLeftY = float(dy);
        vp.Width = float(dw); vp.Height = float(dh);
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        context->RSSetViewports(1, &vp);
        context->RSSetState(raster.Get());
        ID3D11VertexShader* vs_raw = vs.Get();
        ID3D11PixelShader* ps_raw = ps.Get();
        ID3D11ShaderResourceView* srv_raw = in_srv;
        ID3D11SamplerState* sampler_raw = sampler.Get();
        context->VSSetShader(vs_raw, nullptr, 0);
        context->PSSetShader(ps_raw, nullptr, 0);
        context->PSSetShaderResources(0, 1, &srv_raw);
        context->PSSetSamplers(0, 1, &sampler_raw);
        context->IASetInputLayout(nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->Draw(4, 0);
        return SUCCEEDED(swap_chain->Present(1, 0));
    }

    bool render(HWND hwnd, const uint32_t* bgra, int fb_w, int fb_h, int dx, int dy, int dw, int dh) {
        if (!device || !context || !swap_chain) return false;
        if (!ensure_backbuffer(hwnd) || !ensure_texture(fb_w, fb_h)) return false;
        ID3D11ShaderResourceView* null_srv = nullptr;
        context->PSSetShaderResources(0, 1, &null_srv);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(tex.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) return false;
        const size_t row_bytes = size_t(fb_w) * 4u;
        if (mapped.RowPitch == static_cast<UINT>(row_bytes)) {
            std::memcpy(mapped.pData, bgra, row_bytes * size_t(fb_h));
        } else {
            for (int y = 0; y < fb_h; ++y) {
                std::memcpy(static_cast<uint8_t*>(mapped.pData) + size_t(y) * mapped.RowPitch,
                            reinterpret_cast<const uint8_t*>(bgra) + size_t(y) * row_bytes, row_bytes);
            }
        }
        context->Unmap(tex.Get(), 0);
        return render_srv(hwnd, srv.Get(), dx, dy, dw, dh);
    }
};

namespace {
uint16_t g_msg_buttons = 0;
int8_t g_msg_stick_x = 0;
int8_t g_msg_stick_y = 0;

uint16_t vk_to_n64_btn(WPARAM vk) {
    switch (vk) {
        case VK_RETURN: return 0x1000u; // START
        case 'Z':       return 0x8000u; // A
        case 'X':       return 0x4000u; // B
        case 'C':
        case VK_SPACE:  return 0x2000u; // Z-Trigger
        case 'Q':       return 0x0020u; // L
        case 'E':       return 0x0010u; // R
        case 'I':       return 0x0008u; // C-Up
        case 'K':       return 0x0004u; // C-Down
        case 'J':       return 0x0002u; // C-Left
        case 'L':       return 0x0001u; // C-Right
        case 'W':       return 0x0800u; // D-Up
        case 'S':       return 0x0400u; // D-Down
        case 'A':       return 0x0200u; // D-Left
        case 'D':       return 0x0100u; // D-Right
        default:        return 0;
    }
}

LRESULT CALLBACK N64WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        return 1; // Keep GDI from erasing the client area between presents
    }
    if (msg == WM_INPUT) {
        hid_process_raw_input(lp);
        return DefWindowProcA(hwnd, msg, wp, lp);
    }
    if (msg == WM_DESTROY || msg == WM_CLOSE) {
        PostQuitMessage(0);
        ExitProcess(0);
    }
    Win32Display* disp = reinterpret_cast<Win32Display*>(GetWindowLongPtrA(hwnd, GWLP_USERDATA));
    if (msg == WM_SYSKEYDOWN && wp == VK_RETURN && (GetKeyState(VK_MENU) & 0x8000)) {
        if (disp) disp->request_hotkey(Win32Display::HotkeyToggleFullscreen);
        return 0;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        if (wp == VK_F11) { if (disp) disp->request_hotkey(Win32Display::HotkeyToggleFullscreen); return 0; }
        if (wp == VK_F5)  { if (disp) disp->request_hotkey(Win32Display::HotkeyCycleResolution); return 0; }
        if (wp == VK_F6)  { if (disp) disp->request_hotkey(Win32Display::HotkeyCycleFilter); return 0; }
        if (wp == VK_F7)  { if (disp) disp->request_hotkey(Win32Display::HotkeyToggleAspect); return 0; }
        if (wp == VK_ESCAPE) { PostMessageA(hwnd, WM_CLOSE, 0, 0); return 0; }
        g_msg_buttons |= vk_to_n64_btn(wp);
        if (wp == VK_LEFT)  g_msg_stick_x = -80;
        if (wp == VK_RIGHT) g_msg_stick_x =  80;
        if (wp == VK_UP)    g_msg_stick_y =  80;
        if (wp == VK_DOWN)  g_msg_stick_y = -80;
    } else if (msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        g_msg_buttons &= static_cast<uint16_t>(~vk_to_n64_btn(wp));
        if (wp == VK_LEFT && g_msg_stick_x < 0)  g_msg_stick_x = 0;
        if (wp == VK_RIGHT && g_msg_stick_x > 0) g_msg_stick_x = 0;
        if (wp == VK_UP && g_msg_stick_y > 0)    g_msg_stick_y = 0;
        if (wp == VK_DOWN && g_msg_stick_y < 0)  g_msg_stick_y = 0;
    } else if (msg == WM_KILLFOCUS) {
        g_msg_buttons = 0;
        g_msg_stick_x = 0;
        g_msg_stick_y = 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}
} // namespace

Win32Display::Win32Display(int width, int height)
    : width_(width), height_(height), bgra_buffer_(320 * 240, 0xFF101828u) {}

uint8_t Win32Display::take_hotkeys() {
    const uint8_t keys = pending_hotkeys_;
    pending_hotkeys_ = 0;
    return keys;
}

void Win32Display::set_aspect_mode(int mode) {
    aspect_mode_ = (mode == 1) ? 1 : 0;
    refresh_current_aspect();
}

void Win32Display::set_window_resolution(int width, int height) {
    if (width <= 0 || height <= 0) {
        // auto: default windowed client area
        width_ = 640;
        height_ = 480;
        fixed_resolution_ = false;
    } else {
        width_ = width;
        height_ = height;
        fixed_resolution_ = true;
    }
    if (!hwnd_) return;
    HWND hwnd = static_cast<HWND>(hwnd_);
    RECT rc{0, 0, width_, height_};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    const int win_w = rc.right - rc.left;
    const int win_h = rc.bottom - rc.top;
    if (fullscreen_) {
        if (has_windowed_rect_) {
            windowed_right_ = windowed_left_ + win_w;
            windowed_bottom_ = windowed_top_ + win_h;
        }
        return;
    }
    SetWindowPos(hwnd, nullptr, 0, 0, win_w, win_h, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    refresh_current_aspect();
}

void Win32Display::prepare_d3d11_texture(int fb_width, int fb_height) {
    if (d3d_ && fb_width > 0 && fb_height > 0) {
        d3d_->ensure_texture(fb_width, fb_height);
    }
}

ID3D11Device* Win32Display::d3d11_device() const noexcept {
    return d3d_ ? d3d_->device.Get() : nullptr;
}

ID3D11DeviceContext* Win32Display::d3d11_context() const noexcept {
    return d3d_ ? d3d_->context.Get() : nullptr;
}

bool Win32Display::present_d3d11_texture(void* srv, int fb_width, int fb_height) {
    if (!d3d_ || !hwnd_ || !srv || fb_width <= 0 || fb_height <= 0) return false;
    RECT client{};
    if (!GetClientRect(static_cast<HWND>(hwnd_), &client)) return false;
    const int cw = client.right - client.left;
    const int ch = client.bottom - client.top;
    if (cw <= 0 || ch <= 0) return false;
    int dx = 0, dy = 0, dw = 1, dh = 1;
    compute_present_rect(cw, ch, dx, dy, dw, dh);
    return d3d_->render_srv(static_cast<HWND>(hwnd_), static_cast<ID3D11ShaderResourceView*>(srv), dx, dy, dw, dh);
}

void Win32Display::refresh_current_aspect() {
    if (!hwnd_) {
        current_aspect_ = float(width_) / float(std::max(1, height_));
        return;
    }
    RECT client{};
    if (GetClientRect(static_cast<HWND>(hwnd_), &client)) {
        const int cw = client.right - client.left;
        const int ch = client.bottom - client.top;
        if (cw > 0 && ch > 0) current_aspect_ = float(cw) / float(ch);
    }
}

void Win32Display::set_window_title(const std::string& title) {
    if (hwnd_) SetWindowTextA(static_cast<HWND>(hwnd_), title.c_str());
}

void Win32Display::toggle_fullscreen() {
    set_fullscreen(!fullscreen_);
}

void Win32Display::set_fullscreen(bool fullscreen) {
    if (!hwnd_) { fullscreen_ = fullscreen; return; }
    if (fullscreen_ == fullscreen) return;
    HWND hwnd = static_cast<HWND>(hwnd_);
    if (fullscreen) {
        RECT wr{};
        if (GetWindowRect(hwnd, &wr)) {
            windowed_left_ = wr.left; windowed_top_ = wr.top;
            windowed_right_ = wr.right; windowed_bottom_ = wr.bottom;
            has_windowed_rect_ = true;
        }
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (!mon || !GetMonitorInfoA(mon, &mi)) {
            RECT work{};
            SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
            mi.rcMonitor = work;
        }
        const LONG_PTR style = WS_POPUP | WS_VISIBLE;
        SetWindowLongPtrA(hwnd, GWL_STYLE, style);
        SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        fullscreen_ = true;
        SetForegroundWindow(hwnd);
    } else {
        const LONG_PTR style = WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN;
        SetWindowLongPtrA(hwnd, GWL_STYLE, style);
        RECT wr{};
        if (has_windowed_rect_) {
            wr.left = static_cast<LONG>(windowed_left_); wr.top = static_cast<LONG>(windowed_top_);
            wr.right = static_cast<LONG>(windowed_right_); wr.bottom = static_cast<LONG>(windowed_bottom_);
        } else {
            wr = {0, 0, width_, height_};
            AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
            const int w = wr.right - wr.left, h = wr.bottom - wr.top;
            wr = {CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT + w, CW_USEDEFAULT + h};
        }
        SetWindowPos(hwnd, HWND_TOP, wr.left, wr.top, wr.right - wr.left, wr.bottom - wr.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        fullscreen_ = false;
    }
    refresh_current_aspect();
}

Win32Display::~Win32Display() {
    set_rumble(false);
    shutdown_d3d11();
    if (hwnd_) DestroyWindow(static_cast<HWND>(hwnd_));
}

bool Win32Display::init_d3d11() {
    if (d3d_) return true;
    if (!hwnd_) return false;
    D3D11Presenter* presenter = new (std::nothrow) D3D11Presenter();
    if (!presenter) return false;
    if (!presenter->init(static_cast<HWND>(hwnd_))) {
        delete presenter;
        return false;
    }
    d3d_ = presenter;
    return true;
}

void Win32Display::shutdown_d3d11() {
    delete d3d_;
    d3d_ = nullptr;
}

void Win32Display::compute_present_rect(int client_w, int client_h, int& x, int& y, int& w, int& h) {
    current_aspect_ = float(client_w) / float(std::max(1, client_h));
    if (aspect_mode_ == 1) {
        // Dynamic widescreen: fill the whole client area with zero letterbox bars.
        x = 0; y = 0; w = client_w; h = client_h;
        return;
    }
    // Strict 4:3 pillarboxed/letterboxed viewport.
    if (int64_t(client_w) * 3 > int64_t(client_h) * 4) {
        h = client_h;
        w = int(int64_t(client_h) * 4 / 3);
    } else {
        w = client_w;
        h = int(int64_t(client_w) * 3 / 4);
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    x = (client_w - w) / 2;
    y = (client_h - h) / 2;
}

void Win32Display::set_rumble(bool active) {
    static bool s_last_active = false;
    if (active == s_last_active) return;
    s_last_active = active;
    auto set_fn = get_xinput_set_fn();
    if (!set_fn) return;
    XINPUT_VIBRATION vib{};
    vib.wLeftMotorSpeed = active ? 45000 : 0;
    vib.wRightMotorSpeed = active ? 55000 : 0;
    auto get_fn = get_xinput_fn();
    for (DWORD port = 0; port < 4; ++port) {
        XINPUT_STATE st{};
        if (!get_fn || get_fn(port, &st) == ERROR_SUCCESS) {
            set_fn(port, &vib);
            if (get_fn) break;
        }
    }
}

bool Win32Display::create_window(const std::string& title) {
    HINSTANCE hInst = GetModuleHandleA(nullptr);
    WNDCLASSA wc{};
    wc.style = CS_OWNDC | CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = N64WndProc;
    wc.hInstance = hInst;
    wc.lpszClassName = "N64AutoRecompWindow";
    wc.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    RegisterClassA(&wc);

    const DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE | WS_CLIPCHILDREN;
    RECT rc{0, 0, width_, height_};
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);

    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, title.c_str(),
                                style,
                                CW_USEDEFAULT, CW_USEDEFAULT,
                                rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, hInst, nullptr);
    hwnd_ = hwnd;
    if (hwnd) {
        SetWindowLongPtrA(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        RAWINPUTDEVICE rid[2]{};
        rid[0].usUsagePage = 0x01; // Generic desktop
        rid[0].usUsage = 0x04;     // Joystick
        rid[0].dwFlags = RIDEV_INPUTSINK;
        rid[0].hwndTarget = hwnd;
        rid[1].usUsagePage = 0x01;
        rid[1].usUsage = 0x05;     // Gamepad
        rid[1].dwFlags = RIDEV_INPUTSINK;
        rid[1].hwndTarget = hwnd;
        RegisterRawInputDevices(rid, 2, sizeof(RAWINPUTDEVICE));
        if (fullscreen_) {
            fullscreen_ = false;
            set_fullscreen(true);
        }
        init_d3d11();
        refresh_current_aspect();
        ShowWindow(hwnd, SW_SHOW);
        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);
        SetFocus(hwnd);
    }
    return hwnd != nullptr;
}

bool Win32Display::pump_events() {
    MSG msg{};
    while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) return false;
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return true;
}

void Win32Display::present_rdram_framebuffer(const uint8_t* rdram, size_t rdram_size,
                                             uint32_t fb_phys_addr, int fb_width, int fb_height, bool is_32bit) {
    if (!hwnd_ || !rdram) return;
    if (static_cast<int>(bgra_buffer_.size()) != fb_width * fb_height) {
        bgra_buffer_.resize(fb_width * fb_height);
    }

    const uint32_t phys = fb_phys_addr & 0x1FFFFFFFu;
    const size_t bytes_needed = static_cast<size_t>(fb_width * fb_height * (is_32bit ? 4 : 2));

    // 5-bit -> 8-bit expansion table; RDRAM is read directly in native big-endian order (no 32-bit word swap).
    static uint8_t expand5[32];
    static bool expand_init = false;
    if (!expand_init) {
        for (int v = 0; v < 32; ++v) expand5[v] = static_cast<uint8_t>((v << 3) | (v >> 2));
        expand_init = true;
    }
    if (phys != 0 && phys + bytes_needed <= rdram_size) {
        for (int i = 0; i < fb_width * fb_height; ++i) {
            if (!is_32bit) {
                uint16_t px = (uint16_t(rdram[phys + i * 2]) << 8) | uint16_t(rdram[phys + i * 2 + 1]);
                bgra_buffer_[i] = 0xFF000000u | (uint32_t(expand5[(px >> 11) & 0x1F]) << 16) |
                                  (uint32_t(expand5[(px >> 6) & 0x1F]) << 8) | uint32_t(expand5[(px >> 1) & 0x1F]);
            } else {
                uint8_t r = rdram[phys + i * 4 + 0];
                uint8_t g = rdram[phys + i * 4 + 1];
                uint8_t b = rdram[phys + i * 4 + 2];
                bgra_buffer_[i] = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
            }
        }
    }

    present_bgra_framebuffer(bgra_buffer_.data(), fb_width, fb_height);
}

void Win32Display::present_bgra_framebuffer(const uint32_t* bgra, int fb_width, int fb_height) {
    if (!hwnd_ || !bgra || fb_width <= 0 || fb_height <= 0) return;
    HWND hwnd = static_cast<HWND>(hwnd_);
    RECT client{};
    GetClientRect(hwnd, &client);
    const int client_w = client.right - client.left;
    const int client_h = client.bottom - client.top;
    if (client_w <= 0 || client_h <= 0) return;

    int dst_x = 0, dst_y = 0, dst_w = 0, dst_h = 0;
    compute_present_rect(client_w, client_h, dst_x, dst_y, dst_w, dst_h);

    // Hardware GPU path: dynamic BGRA texture + fullscreen quad into exact-aspect viewport.
    if (d3d_ && d3d_->render(hwnd, bgra, fb_width, fb_height, dst_x, dst_y, dst_w, dst_h)) {
        return;
    }

    // Software GDI fallback if D3D11 initialization or presentation is unavailable.
    if (dst_x > 0 || dst_y > 0 || dst_w < client_w || dst_h < client_h) {
        HDC hdc = GetDC(hwnd);
        HBRUSH black = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
        if (dst_x > 0) { RECT r{0, 0, dst_x, client_h}; FillRect(hdc, &r, black); }
        if (dst_x + dst_w < client_w) { RECT r{dst_x + dst_w, 0, client_w, client_h}; FillRect(hdc, &r, black); }
        if (dst_y > 0) { RECT r{dst_x, 0, dst_x + dst_w, dst_y}; FillRect(hdc, &r, black); }
        if (dst_y + dst_h < client_h) { RECT r{dst_x, dst_y + dst_h, dst_x + dst_w, client_h}; FillRect(hdc, &r, black); }
        ReleaseDC(hwnd, hdc);
    }
    HDC hdc = GetDC(hwnd);
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = fb_width;
    bmi.bmiHeader.biHeight = -fb_height; // Top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    SetStretchBltMode(hdc, COLORONCOLOR);
    StretchDIBits(hdc, dst_x, dst_y, dst_w, dst_h, 0, 0, fb_width, fb_height,
                  bgra, &bmi, DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(hwnd, hdc);
}

uint16_t Win32Display::poll_n64_buttons() const {
    if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) ExitProcess(0);
    uint16_t btn = static_cast<uint16_t>(g_msg_buttons | g_hid_pad.buttons);
    if ((GetAsyncKeyState(VK_RETURN) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) btn |= 0x1000u; // START (Alt+Enter is fullscreen)
    if (GetAsyncKeyState('Z') & 0x8000)       btn |= 0x8000u; // A
    if (GetAsyncKeyState('X') & 0x8000)       btn |= 0x4000u; // B
    if ((GetAsyncKeyState('C') & 0x8000) || (GetAsyncKeyState(VK_SPACE) & 0x8000)) btn |= 0x2000u; // Z-Trigger
    if (GetAsyncKeyState('Q') & 0x8000)       btn |= 0x0020u; // L
    if (GetAsyncKeyState('E') & 0x8000)       btn |= 0x0010u; // R
    if (GetAsyncKeyState('I') & 0x8000)       btn |= 0x0008u; // C-Up
    if (GetAsyncKeyState('K') & 0x8000)       btn |= 0x0004u; // C-Down
    if (GetAsyncKeyState('J') & 0x8000)       btn |= 0x0002u; // C-Left
    if (GetAsyncKeyState('L') & 0x8000)       btn |= 0x0001u; // C-Right
    if (GetAsyncKeyState('W') & 0x8000)       btn |= 0x0800u; // D-Up

    XINPUT_STATE xs{};
    if (poll_xinput_port0(xs)) {
        const WORD xb = xs.Gamepad.wButtons;
        if (xb & XINPUT_GAMEPAD_START)          btn |= 0x1000u; // START
        if (xb & XINPUT_GAMEPAD_A)              btn |= 0x8000u; // A (Jump)
        if (xb & XINPUT_GAMEPAD_X)              btn |= 0x4000u; // B (Tail Whip / Tongue)
        if ((xb & XINPUT_GAMEPAD_LEFT_SHOULDER) || xs.Gamepad.bLeftTrigger > 64) btn |= 0x2000u; // Z-Trigger (Crouch / Karate Kick)
        if (xb & XINPUT_GAMEPAD_RIGHT_SHOULDER) btn |= 0x0010u; // R (Camera Center)
        if (xs.Gamepad.bRightTrigger > 64)      btn |= 0x0020u; // L
        if (xb & XINPUT_GAMEPAD_DPAD_UP)        btn |= 0x0800u;
        if (xb & XINPUT_GAMEPAD_DPAD_DOWN)      btn |= 0x0400u;
        if (xb & XINPUT_GAMEPAD_DPAD_LEFT)      btn |= 0x0200u;
        if (xb & XINPUT_GAMEPAD_DPAD_RIGHT)     btn |= 0x0100u;
        if (xb & XINPUT_GAMEPAD_Y)              btn |= 0x0008u; // C-Up (First-Person Look)
        if (xb & XINPUT_GAMEPAD_B)              btn |= 0x0004u; // C-Down
        if (xs.Gamepad.sThumbRY >  14000)       btn |= 0x0008u; // Right Stick -> C-Up
        if (xs.Gamepad.sThumbRY < -14000)       btn |= 0x0004u; // Right Stick -> C-Down
        if (xs.Gamepad.sThumbRX < -14000)       btn |= 0x0001u; // Right Stick Left -> Camera Left
        if (xs.Gamepad.sThumbRX >  14000)       btn |= 0x0002u; // Right Stick Right -> Camera Right
    }
    if (GetAsyncKeyState('S') & 0x8000)       btn |= 0x0400u; // D-Down
    if (GetAsyncKeyState('A') & 0x8000)       btn |= 0x0200u; // D-Left
    if (GetAsyncKeyState('D') & 0x8000)       btn |= 0x0100u; // D-Right
    return btn;
}

int8_t Win32Display::poll_stick_x() const {
    int x = g_msg_stick_x;
    if (GetAsyncKeyState(VK_LEFT) & 0x8000)  x = -80;
    if (GetAsyncKeyState(VK_RIGHT) & 0x8000) x =  80;
    XINPUT_STATE xs{};
    if (poll_xinput_port0(xs) && std::abs(xs.Gamepad.sThumbLX) > 4500) {
        x = std::clamp(int(xs.Gamepad.sThumbLX) / 409, -80, 80);
    }
    if (g_hid_pad.stick_x != 0) x = g_hid_pad.stick_x;
    return static_cast<int8_t>(std::clamp(x, -80, 80));
}

int8_t Win32Display::poll_stick_y() const {
    int y = g_msg_stick_y;
    if (GetAsyncKeyState(VK_UP) & 0x8000)    y =  80;
    if (GetAsyncKeyState(VK_DOWN) & 0x8000)  y = -80;
    XINPUT_STATE xs{};
    if (poll_xinput_port0(xs) && std::abs(xs.Gamepad.sThumbLY) > 4500) {
        y = std::clamp(int(xs.Gamepad.sThumbLY) / 409, -80, 80);
    }
    if (g_hid_pad.stick_y != 0) y = g_hid_pad.stick_y;
    return static_cast<int8_t>(std::clamp(y, -80, 80));
}

int Win32Display::poll_bank_switch(int current_bank) {
    for (int b = 0; b < 4; ++b) {
        if ((GetAsyncKeyState(VK_F1 + b) & 0x8000) && current_bank != b) {
            if (hwnd_) {
                char title[128];
                std::snprintf(title, sizeof(title), "GEX: ENTER THE GECKO - 4x Mega Pak [Bank %d/4]", b + 1);
                SetWindowTextA(static_cast<HWND>(hwnd_), title);
            }
            return b;
        }
    }
    return current_bank;
}

} // namespace n64_rt



