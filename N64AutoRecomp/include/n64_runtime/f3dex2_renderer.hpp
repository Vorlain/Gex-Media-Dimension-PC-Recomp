#pragma once

#include <cstdint>
#include <cstddef>
#include <memory>
#include <vector>
#include <string>
#include <unordered_map>

namespace n64_rt {

class Win32Display;

enum class TextureFilterMode { Auto, N64ThreePoint, Nearest };

// Native software F3DEX (Fast3D EX) display-list interpreter + RDP-style rasterizer.
// Draws into an internal-resolution BGRA8888 framebuffer and keeps the 320x240 RGBA5551
// RDRAM framebuffer mirror updated for CPU readbacks and Win32Display presentation.
class F3dex2Renderer {
public:
    F3dex2Renderer();
    ~F3dex2Renderer();
    F3dex2Renderer(const F3dex2Renderer&) = delete;
    F3dex2Renderer& operator=(const F3dex2Renderer&) = delete;

    bool initialize_gpu(void* d3d_device, void* d3d_context);
    [[nodiscard]] bool gpu_active() const noexcept;
    bool present_gpu(Win32Display& display);

    void set_resolution_scale(int scale);
    [[nodiscard]] int resolution_scale() const noexcept { return res_scale_; }
    void set_texture_filter(TextureFilterMode mode) noexcept { texture_filter_ = mode; }
    [[nodiscard]] TextureFilterMode texture_filter() const noexcept { return texture_filter_; }
    void set_widescreen_16x9(bool enabled) noexcept { widescreen_16x9_ = enabled; }
    [[nodiscard]] bool widescreen_16x9() const noexcept { return widescreen_16x9_; }
    void set_current_aspect(float aspect) noexcept {
        current_aspect_ = (aspect > 0.1f) ? aspect : (4.0f / 3.0f);
    }
    [[nodiscard]] float current_aspect() const noexcept { return current_aspect_; }
    void preallocate_framebuffer(uint32_t cimg);
    [[nodiscard]] const std::vector<uint32_t>* hi_fb_for(uint32_t cimg) const noexcept;
    [[nodiscard]] const std::vector<uint32_t>& hi_fb() const noexcept;
    [[nodiscard]] int hi_width() const noexcept { return 320 * res_scale_; }
    [[nodiscard]] int hi_height() const noexcept { return 240 * res_scale_; }

    void execute_frame(uint8_t* rdram, size_t rdram_size, uint32_t& active_fb_phys);
    void submit_dl(uint8_t* rdram, size_t rdram_size, uint32_t dl_vaddr, uint32_t& active_fb_phys);

private:
    struct Mat4 { float m[4][4]; };
    struct Vtx { float x, y, z, w, r, g, b, a, s, t; };
    struct SVtx { float x, y, z, oow, r, g, b, a, so, to, fog; };
    struct Color { float r, g, b, a; };
    struct Light { uint8_t r = 0, g = 0, b = 0; int8_t x = 0, y = 0, z = 0; };
    struct TileDesc {
        uint8_t fmt = 0, siz = 0, pal = 0, cms = 0, cmt = 0, masks = 0, maskt = 0;
        uint16_t line = 0, tmem = 0;
        uint16_t sl = 0, tl = 0, sh = 0, th = 0; // 10.2 fixed
    };
    struct Mux { uint8_t rgb[2][4]; uint8_t alpha[2][4]; };

    void begin_frame(uint8_t* rdram, size_t rdram_size, uint32_t& active_fb_phys);
    void select_hi_fb(uint32_t cimg);
    void sync_hi_fb_to_rdram();
    void run_dl(uint32_t dl_vaddr, int depth);
    uint32_t resolve_addr(uint32_t seg_addr) const;
    bool valid(uint32_t phys, uint32_t bytes) const { return phys != 0 && size_t(phys) + bytes <= rdram_size_; }

    // geometry
    void load_matrix(uint32_t phys, Mat4& out) const;
    void do_vertices(uint32_t addr, int n, int v0);
    void draw_triangle(int i0, int i1, int i2);
    void raster_triangle(const SVtx& a, const SVtx& b, const SVtx& c);

    // textures
    void load_block(uint32_t w0, uint32_t w1);
    void load_tile(uint32_t w0, uint32_t w1);
    void load_tlut(uint32_t w0, uint32_t w1);
    Color fetch_texel(const TileDesc& t, int s, int tt) const;
    Color sample_tile(int tile, float s, float t, bool bilerp) const;
    Color sample_tile_fixed(int tile, int32_t s_fx, int32_t t_fx, bool bilerp) const;
    bool use_bilerp(bool state_bilerp) const noexcept;

    // pixel pipeline
    Color combine_cycle(int cyc, const Color& comb, const Color& t0, const Color& t1, const Color& shade) const;
    Color run_combiner(const Color& shade, float s, float t, int tile, bool bilerp) const;
    Color run_combiner_fixed(const Color& shade, int32_t s_fx, int32_t t_fx, int tile, bool bilerp) const;
    float compute_fog(float z) const;
    bool fog_blend_selected() const;
    void apply_fog(Color& c, float fog_alpha) const;
    void write_fragment(int x, int y, Color c);
    void put_hi_5551(int hx, int hy, uint16_t c);
    void write_rdram_mirror(int hx, int hy, uint16_t c);
    void fill_rect(uint32_t w0, uint32_t w1);
    void tex_rect(uint32_t w0, uint32_t w1, int s0, int t0, int dsdx, int dtdy, bool flip);
    void set_combine(uint32_t w0, uint32_t w1);
    int cycle_type() const { return int((other_h_ >> 20) & 3); }
    float rdp_blend_alpha(float comb_alpha) const noexcept;

    uint8_t* rdram_ = nullptr;
    size_t rdram_size_ = 0;
    uint32_t* active_fb_ = nullptr;

    int res_scale_ = 1;
    TextureFilterMode texture_filter_ = TextureFilterMode::N64ThreePoint;
    bool widescreen_16x9_ = false;
    float current_aspect_ = 4.0f / 3.0f;
    std::unordered_map<uint32_t, std::vector<uint32_t>> hi_fb_by_cimg_;
    std::vector<uint32_t>* hi_fb_cur_ = nullptr;

    uint32_t seg_base_[16]{};
    uint8_t tmem_[4096]{};
    TileDesc tiles_[8]{};
    uint32_t tlut_base_ = 0x800;

    uint32_t cimg_ = 0, cimg_w_ = 320, cimg_siz_ = 2;
    uint32_t zimg_ = 0;
    std::vector<uint16_t> z_internal_;
    uint32_t timg_phys_ = 0, timg_fmt_ = 0, timg_siz_ = 2, timg_w_ = 320;
    uint64_t tmem_version_ = 0;

    uint32_t fill_color_ = 0, prim_color_ = 0xFFFFFFFFu, env_color_ = 0xFFFFFFFFu, blend_color_ = 0;
    uint32_t fog_color_ = 0;
    int32_t fog_mul_ = 0, fog_off_ = 0;
    bool fog_color_set_ = false;
    bool fog_active_this_frame_ = false;
    bool fog_active_last_frame_ = false;
    float prim_lodfrac_ = 0.0f;
    uint32_t geom_ = 0, other_l_ = 0, other_h_ = 0;
    Mux mux_{};
    bool mux_t1_ = false;

    bool tex_on_ = true;
    int tex_tile_ = 0;
    float tex_sc_s_ = 1.0f, tex_sc_t_ = 1.0f;
    int sc_x0_ = 0, sc_y0_ = 0, sc_x1_ = 640, sc_y1_ = 480;

    Mat4 mv_{}, proj_{};
    Mat4 mv_stack_[12]{};
    int mv_sp_ = 0;
    float vp_sx_ = 320.0f, vp_sy_ = 240.0f, vp_tx_ = 320.0f, vp_ty_ = 240.0f;
    Light lights_[10]{};
    int num_lights_ = 0;
    Vtx vtx_[64]{};

    int stat_tris_ = 0, stat_rects_ = 0, stat_cmds_ = 0;
    int frame_no_ = 0;
    // diagnostics
    int d_vtx_cmds_ = 0, d_tri_cmds_ = 0, d_dl_calls_ = 0, d_tris_in_ = 0;
    int d_rej_clip_ = 0, d_rej_cull_ = 0, d_rej_z_ = 0, d_rej_off_ = 0, d_drawn_ = 0;
    int d_big_logged_ = 0;
    std::vector<std::string> d_samples_;
    std::vector<std::string> d_mtx_log_;
    uint32_t d_first_vtx_w0_ = 0;
    int d_mtx_cmds_ = 0;
    bool f3dex2_ = false;
    struct GpuRenderer;
    std::unique_ptr<GpuRenderer> gpu_;
};

} // namespace n64_rt
