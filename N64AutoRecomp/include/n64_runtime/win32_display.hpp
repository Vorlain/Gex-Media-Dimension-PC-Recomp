#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace n64_rt {

struct D3D11Presenter;

class Win32Display {
public:
    enum Hotkey : uint8_t {
        HotkeyToggleFullscreen = 1u << 0,
        HotkeyCycleResolution  = 1u << 1,
        HotkeyCycleFilter      = 1u << 2,
        HotkeyToggleAspect     = 1u << 3,
    };

    Win32Display(int width = 640, int height = 480);
    ~Win32Display();

    bool create_window(const std::string& title);
    void prepare_d3d11_texture(int fb_width, int fb_height);
    ID3D11Device* d3d11_device() const noexcept;
    ID3D11DeviceContext* d3d11_context() const noexcept;
    bool present_d3d11_texture(void* srv, int fb_width, int fb_height);
    // Pumps Windows messages; returns false if user closed the window
    bool pump_events();

    // Presents a BGRA8888 framebuffer with GPU scaling and aspect-ratio-preserving viewport.
    void present_bgra_framebuffer(const uint32_t* bgra, int fb_width, int fb_height);

    // Reads N64 16-bit RGBA5551 or 32-bit RGBA8888 framebuffer from RDRAM and blits to window
    void present_rdram_framebuffer(const uint8_t* rdram, size_t rdram_size,
                                   uint32_t fb_phys_addr, int fb_width = 320, int fb_height = 240, bool is_32bit = false);

    // Window / hotkey controls
    void toggle_fullscreen();
    void set_fullscreen(bool fullscreen);
    [[nodiscard]] bool is_fullscreen() const noexcept { return fullscreen_; }
    void set_aspect_mode(int mode);
    [[nodiscard]] int aspect_mode() const noexcept { return aspect_mode_; }
    void set_window_resolution(int width, int height);
    [[nodiscard]] int window_width() const noexcept { return width_; }
    [[nodiscard]] int window_height() const noexcept { return height_; }
    [[nodiscard]] bool fixed_resolution() const noexcept { return fixed_resolution_; }
    void refresh_current_aspect();
    [[nodiscard]] float current_aspect() const noexcept { return current_aspect_; }
    void set_window_title(const std::string& title);
    void request_hotkey(uint8_t hotkey) { pending_hotkeys_ |= hotkey; }
    [[nodiscard]] uint8_t take_hotkeys();

    // Reads current keyboard state mapped to N64 OSContPad button bitmask
    [[nodiscard]] uint16_t poll_n64_buttons() const;
    [[nodiscard]] int8_t poll_stick_x() const;
    [[nodiscard]] int8_t poll_stick_y() const;
    void* hwnd() const { return hwnd_; }
    [[nodiscard]] bool using_d3d11() const noexcept { return d3d_ != nullptr; }
    int poll_bank_switch(int current_bank);
    void set_rumble(bool active);

private:
    bool init_d3d11();
    void shutdown_d3d11();
    void compute_present_rect(int client_w, int client_h, int& x, int& y, int& w, int& h);

    int width_ = 640;
    int height_ = 480;
    bool fixed_resolution_ = false;
    void* hwnd_ = nullptr;
    bool fullscreen_ = false;
    int aspect_mode_ = 0; // 0 = 4:3 pillarboxed, 1 = full-client dynamic widescreen
    float current_aspect_ = 4.0f / 3.0f;
    bool has_windowed_rect_ = false;
    long long windowed_left_ = 0, windowed_top_ = 0, windowed_right_ = 640, windowed_bottom_ = 480;
    uint8_t pending_hotkeys_ = 0;
    std::vector<uint32_t> bgra_buffer_;
    D3D11Presenter* d3d_ = nullptr;
};

} // namespace n64_rt
