#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include "n64_runtime/win32_display.hpp"
#include <SDL3/SDL.h>
#include <SDL3/SDL_opengl.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <mutex>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

static void select_best_discrete_gpu() {
    namespace fs = std::filesystem;
    bool has_nvidia = false;
    bool has_discrete_drm = false;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("/sys/class/drm", ec)) {
        const std::string name = entry.path().filename().string();
        if (name.rfind("card", 0) != 0 || name.find('-') != std::string::npos) continue;
        fs::path dev = entry.path() / "device";
        std::string vendor, boot_vga = "0";
        if (std::ifstream vf(dev / "vendor"); vf) std::getline(vf, vendor);
        if (std::ifstream bf(dev / "boot_vga"); bf) std::getline(bf, boot_vga);
        if (vendor == "0x10de") {
            has_nvidia = true;
        } else if (boot_vga == "0" && (vendor == "0x1002" || vendor == "0x8086")) {
            has_discrete_drm = true;
        }
    }
    if (has_nvidia) {
        setenv("__NV_PRIME_RENDER_OFFLOAD", "1", 0);
        setenv("__GLX_VENDOR_LIBRARY_NAME", "nvidia", 0);
        setenv("__VK_LAYER_NV_optimus", "NVIDIA_only", 0);
    } else if (has_discrete_drm) {
        setenv("DRI_PRIME", "1", 0);
    }
}

#include <thread>

namespace n64_rt {

struct D3D11Presenter {
    SDL_Window* win = nullptr;
    SDL_GLContext gl = nullptr;
    GLuint fb_tex = 0;
    int tex_w = 0;
    int tex_h = 0;
    SDL_Gamepad* pad = nullptr;
    int bank_switch = 0;
};

namespace {
std::mutex g_sdl_audio_mtx;
SDL_AudioStream* g_sdl_audio_stream = nullptr;
uint32_t g_sdl_audio_rate = 0;
} // namespace

void n64_sdl3_submit_audio(const int16_t* stereo_pcm, size_t byte_len, uint32_t rate_hz) {
    if (!stereo_pcm || byte_len == 0 || rate_hz == 0) return;
    std::lock_guard<std::mutex> lk(g_sdl_audio_mtx);
    if (!g_sdl_audio_stream || g_sdl_audio_rate != rate_hz) {
        if (g_sdl_audio_stream) SDL_DestroyAudioStream(g_sdl_audio_stream);
        SDL_AudioSpec spec{SDL_AUDIO_S16, 2, int(rate_hz)};
        g_sdl_audio_stream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (g_sdl_audio_stream) SDL_ResumeAudioStreamDevice(g_sdl_audio_stream);
        g_sdl_audio_rate = rate_hz;
    }
    if (g_sdl_audio_stream) SDL_PutAudioStreamData(g_sdl_audio_stream, stereo_pcm, int(byte_len));
}

int n64_sdl3_queued_bytes() {
    return g_sdl_audio_stream ? SDL_GetAudioStreamQueued(g_sdl_audio_stream) : 0;
}
void n64_sdl3_close_audio() {
    std::lock_guard<std::mutex> lk(g_sdl_audio_mtx);
    if (g_sdl_audio_stream) { SDL_DestroyAudioStream(g_sdl_audio_stream); g_sdl_audio_stream = nullptr; }
    g_sdl_audio_rate = 0;
}

Win32Display::Win32Display(int width, int height)
    : width_(width > 0 ? width : 640), height_(height > 0 ? height : 480) {}

Win32Display::~Win32Display() { shutdown_d3d11(); }
bool Win32Display::init_d3d11() { return false; }

void Win32Display::shutdown_d3d11() {
    if (!d3d_) return;
    if (d3d_->pad) SDL_CloseGamepad(d3d_->pad);
    if (d3d_->fb_tex) glDeleteTextures(1, &d3d_->fb_tex);
    if (d3d_->gl) SDL_GL_DestroyContext(d3d_->gl);
    if (d3d_->win) SDL_DestroyWindow(d3d_->win);
    delete d3d_;
    d3d_ = nullptr;
    hwnd_ = nullptr;
}

bool Win32Display::create_window(const std::string& title) {
    select_best_discrete_gpu();
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) return false;
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_COMPATIBILITY);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    d3d_ = new D3D11Presenter();
    d3d_->win = SDL_CreateWindow(title.c_str(), width_, height_, SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!d3d_->win) { delete d3d_; d3d_ = nullptr; return false; }
    d3d_->gl = SDL_GL_CreateContext(d3d_->win);
    if (!d3d_->gl) { SDL_DestroyWindow(d3d_->win); delete d3d_; d3d_ = nullptr; return false; }
    SDL_GL_MakeCurrent(d3d_->win, d3d_->gl);
    SDL_GL_SetSwapInterval(0);
    glGenTextures(1, &d3d_->fb_tex);
    glBindTexture(GL_TEXTURE_2D, d3d_->fb_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    hwnd_ = d3d_->win;
    SDL_GetWindowSizeInPixels(d3d_->win, &width_, &height_);
    refresh_current_aspect();
    return true;
}

void Win32Display::prepare_d3d11_texture(int, int) {}
ID3D11Device* Win32Display::d3d11_device() const noexcept { return nullptr; }
ID3D11DeviceContext* Win32Display::d3d11_context() const noexcept { return nullptr; }
bool Win32Display::present_d3d11_texture(void* tex_ptr, int fb_width, int fb_height) {
    if (!d3d_ || !d3d_->win || !d3d_->gl || !tex_ptr || fb_width <= 0 || fb_height <= 0) return false;
    GLuint gl_tex = static_cast<GLuint>(reinterpret_cast<uintptr_t>(tex_ptr));
    SDL_GL_MakeCurrent(d3d_->win, d3d_->gl);
    SDL_GetWindowSizeInPixels(d3d_->win, &width_, &height_);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    glUseProgram(0);
    glBindVertexArray(0);
    glViewport(0, 0, width_, height_);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);

    int vx = 0, vy = 0, vw = width_, vh = height_;
    compute_present_rect(width_, height_, vx, vy, vw, vh);
    glViewport(vx, vy, vw, vh);

    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, gl_tex);
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glColor4f(1.f, 1.f, 1.f, 1.f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.f, 0.f); glVertex2f(-1.f, -1.f);
    glTexCoord2f(1.f, 0.f); glVertex2f( 1.f, -1.f);
    glTexCoord2f(1.f, 1.f); glVertex2f( 1.f,  1.f);
    glTexCoord2f(0.f, 1.f); glVertex2f(-1.f,  1.f);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    SDL_GL_SwapWindow(d3d_->win);
    return true;
}

bool Win32Display::pump_events() {
    if (!d3d_ || !d3d_->win) return false;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_EVENT_QUIT) return false;
        if (ev.type == SDL_EVENT_KEY_DOWN) {
            if (ev.key.scancode == SDL_SCANCODE_ESCAPE) return false;
            if (ev.key.scancode == SDL_SCANCODE_F11) toggle_fullscreen();
            if (ev.key.scancode == SDL_SCANCODE_F5) pending_hotkeys_ |= HotkeyCycleResolution;
            if (ev.key.scancode == SDL_SCANCODE_F6) pending_hotkeys_ |= HotkeyCycleFilter;
            if (ev.key.scancode == SDL_SCANCODE_F7) pending_hotkeys_ |= HotkeyToggleAspect;
            if (ev.key.scancode == SDL_SCANCODE_TAB) d3d_->bank_switch ^= 1;
        }
    }
    SDL_GetWindowSizeInPixels(d3d_->win, &width_, &height_);
    refresh_current_aspect();
    return true;
}

void Win32Display::compute_present_rect(int cw, int ch, int& x, int& y, int& w, int& h) {
    current_aspect_ = float(cw) / float(std::max(1, ch));
    if (aspect_mode_ == 1) {
        x = 0; y = 0; w = cw; h = ch;
        return;
    }
    if (int64_t(cw) * 3 > int64_t(ch) * 4) {
        h = ch;
        w = int(int64_t(ch) * 4 / 3);
    } else {
        w = cw;
        h = int(int64_t(cw) * 3 / 4);
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    x = (cw - w) / 2;
    y = (ch - h) / 2;
}

void Win32Display::present_bgra_framebuffer(const uint32_t* bgra, int fb_width, int fb_height) {
    if (!d3d_ || !d3d_->win || !d3d_->gl || !bgra || fb_width <= 0 || fb_height <= 0) return;
    SDL_GL_MakeCurrent(d3d_->win, d3d_->gl);
    glViewport(0, 0, width_, height_);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    int vx = 0, vy = 0, vw = width_, vh = height_;
    compute_present_rect(width_, height_, vx, vy, vw, vh);
    glViewport(vx, vy, vw, vh);
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, d3d_->fb_tex);
    if (d3d_->tex_w != fb_width || d3d_->tex_h != fb_height) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fb_width, fb_height, 0, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
        d3d_->tex_w = fb_width; d3d_->tex_h = fb_height;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fb_width, fb_height, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
    }
    glMatrixMode(GL_PROJECTION); glLoadIdentity();
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glColor4f(1.f, 1.f, 1.f, 1.f);
    glBegin(GL_QUADS);
    glTexCoord2f(0.f, 1.f); glVertex2f(-1.f, -1.f);
    glTexCoord2f(1.f, 1.f); glVertex2f( 1.f, -1.f);
    glTexCoord2f(1.f, 0.f); glVertex2f( 1.f,  1.f);
    glTexCoord2f(0.f, 0.f); glVertex2f(-1.f,  1.f);
    glEnd();
    glDisable(GL_TEXTURE_2D);
    SDL_GL_SwapWindow(d3d_->win);
}

void Win32Display::present_rdram_framebuffer(const uint8_t* rdram, size_t rdram_size,
                                             uint32_t fb_phys_addr, int fb_width, int fb_height, bool is_32bit) {
    if (!rdram || fb_width <= 0 || fb_height <= 0) return;
    const uint32_t base = fb_phys_addr & 0x00FFFFFFu;
    const size_t bpp = is_32bit ? 4u : 2u;
    if (size_t(base) + size_t(fb_width) * size_t(fb_height) * bpp > rdram_size) return;

    bgra_buffer_.resize(size_t(fb_width) * size_t(fb_height));
    const uint8_t* src = rdram + base;
    for (int i = 0; i < fb_width * fb_height; ++i) {
        if (is_32bit) {
            uint8_t r = src[i * 4 + 0], g = src[i * 4 + 1], b = src[i * 4 + 2], a = src[i * 4 + 3];
            bgra_buffer_[i] = (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        } else {
            uint16_t px = uint16_t((uint16_t(src[i * 2 + 0]) << 8) | src[i * 2 + 1]);
            uint8_t r = uint8_t(((px >> 11) & 0x1Fu) * 255u / 31u);
            uint8_t g = uint8_t(((px >>  6) & 0x1Fu) * 255u / 31u);
            uint8_t b = uint8_t(((px >>  1) & 0x1Fu) * 255u / 31u);
            bgra_buffer_[i] = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
        }
    }
    present_bgra_framebuffer(bgra_buffer_.data(), fb_width, fb_height);
}

void Win32Display::toggle_fullscreen() { set_fullscreen(!fullscreen_); }
void Win32Display::set_fullscreen(bool fs) {
    fullscreen_ = fs;
    if (d3d_ && d3d_->win) SDL_SetWindowFullscreen(d3d_->win, fullscreen_);
}
void Win32Display::set_aspect_mode(int mode) { aspect_mode_ = mode; refresh_current_aspect(); }
void Win32Display::set_window_resolution(int w, int h) {
    width_ = w > 0 ? w : 640; height_ = h > 0 ? h : 480;
    if (d3d_ && d3d_->win && !fullscreen_) SDL_SetWindowSize(d3d_->win, width_, height_);
    refresh_current_aspect();
}
void Win32Display::refresh_current_aspect() {
    current_aspect_ = float(std::max(1, width_)) / float(std::max(1, height_));
}
void Win32Display::set_window_title(const std::string& title) {
    if (d3d_ && d3d_->win) SDL_SetWindowTitle(d3d_->win, title.c_str());
}
uint8_t Win32Display::take_hotkeys() {
    uint8_t h = pending_hotkeys_;
    pending_hotkeys_ = 0;
    return h;
}

uint16_t Win32Display::poll_n64_buttons() const {
    uint16_t mask = 0;
    const bool* ks = SDL_GetKeyboardState(nullptr);
    if (ks[SDL_SCANCODE_Z] || ks[SDL_SCANCODE_SPACE]) mask |= 0x8000u;
    if (ks[SDL_SCANCODE_X] || ks[SDL_SCANCODE_LSHIFT]) mask |= 0x4000u;
    if (ks[SDL_SCANCODE_C] || ks[SDL_SCANCODE_LCTRL]) mask |= 0x2000u;
    if (ks[SDL_SCANCODE_RETURN]) mask |= 0x1000u;
    if (ks[SDL_SCANCODE_UP]) mask |= 0x0800u;
    if (ks[SDL_SCANCODE_DOWN]) mask |= 0x0400u;
    if (ks[SDL_SCANCODE_LEFT]) mask |= 0x0200u;
    if (ks[SDL_SCANCODE_RIGHT]) mask |= 0x0100u;
    if (ks[SDL_SCANCODE_Q]) mask |= 0x0020u;
    if (ks[SDL_SCANCODE_E] || ks[SDL_SCANCODE_R]) mask |= 0x0010u;
    if (ks[SDL_SCANCODE_I]) mask |= 0x0008u;
    if (ks[SDL_SCANCODE_K]) mask |= 0x0004u;
    if (ks[SDL_SCANCODE_J]) mask |= 0x0002u;
    if (ks[SDL_SCANCODE_L]) mask |= 0x0001u;

    if (d3d_) {
        if (!d3d_->pad) {
            int count = 0;
            if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
                if (count > 0) d3d_->pad = SDL_OpenGamepad(ids[0]);
                SDL_free(ids);
            }
        }
        if (d3d_->pad && SDL_GamepadConnected(d3d_->pad)) {
            auto btn = [&](SDL_GamepadButton b) { return SDL_GetGamepadButton(d3d_->pad, b); };
            if (btn(SDL_GAMEPAD_BUTTON_SOUTH)) mask |= 0x8000u;
            if (btn(SDL_GAMEPAD_BUTTON_WEST) || btn(SDL_GAMEPAD_BUTTON_EAST)) mask |= 0x4000u;
            if (SDL_GetGamepadAxis(d3d_->pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 8000) mask |= 0x2000u;
            if (btn(SDL_GAMEPAD_BUTTON_START)) mask |= 0x1000u;
            if (btn(SDL_GAMEPAD_BUTTON_DPAD_UP)) mask |= 0x0800u;
            if (btn(SDL_GAMEPAD_BUTTON_DPAD_DOWN)) mask |= 0x0400u;
            if (btn(SDL_GAMEPAD_BUTTON_DPAD_LEFT)) mask |= 0x0200u;
            if (btn(SDL_GAMEPAD_BUTTON_DPAD_RIGHT)) mask |= 0x0100u;
            if (btn(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER)) mask |= 0x0020u;
            if (btn(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER)) mask |= 0x0010u;
            int rx = SDL_GetGamepadAxis(d3d_->pad, SDL_GAMEPAD_AXIS_RIGHTX);
            int ry = SDL_GetGamepadAxis(d3d_->pad, SDL_GAMEPAD_AXIS_RIGHTY);
            if (ry < -12000) mask |= 0x0008u;
            if (ry >  12000) mask |= 0x0004u;
            if (rx < -12000) mask |= 0x0002u;
            if (rx >  12000) mask |= 0x0001u;
        }
    }
    return mask;
}

int8_t Win32Display::poll_stick_x() const {
    const bool* ks = SDL_GetKeyboardState(nullptr);
    if (ks[SDL_SCANCODE_A]) return -80;
    if (ks[SDL_SCANCODE_D]) return  80;
    if (d3d_ && d3d_->pad && SDL_GamepadConnected(d3d_->pad)) {
        int lx = SDL_GetGamepadAxis(d3d_->pad, SDL_GAMEPAD_AXIS_LEFTX);
        if (std::abs(lx) > 3000) return int8_t(std::clamp(lx / 409, -80, 80));
    }
    return 0;
}

int8_t Win32Display::poll_stick_y() const {
    const bool* ks = SDL_GetKeyboardState(nullptr);
    if (ks[SDL_SCANCODE_W]) return  80;
    if (ks[SDL_SCANCODE_S]) return -80;
    if (d3d_ && d3d_->pad && SDL_GamepadConnected(d3d_->pad)) {
        int ly = -SDL_GetGamepadAxis(d3d_->pad, SDL_GAMEPAD_AXIS_LEFTY);
        if (std::abs(ly) > 3000) return int8_t(std::clamp(ly / 409, -80, 80));
    }
    return 0;
}

int Win32Display::poll_bank_switch(int current_bank) { return d3d_ ? d3d_->bank_switch : current_bank; }

void Win32Display::set_rumble(bool active) {
    if (d3d_ && d3d_->pad) SDL_RumbleGamepad(d3d_->pad, active ? 0xFFFFu : 0u, active ? 0xFFFFu : 0u, 250);
}

} // namespace n64_rt
