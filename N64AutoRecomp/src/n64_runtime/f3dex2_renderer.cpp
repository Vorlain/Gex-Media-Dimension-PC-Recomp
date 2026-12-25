#include "n64_runtime/runtime_core.hpp"
#include "n64_runtime/f3dex2_renderer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <mutex>
#include <thread>
#include <unordered_map>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#else
#define _byteswap_ulong __builtin_bswap32
#endif
#include "n64_runtime/win32_display.hpp"

namespace n64_rt {

namespace {
// All RDRAM/TMEM data is kept in native N64 big-endian byte order. Nothing is 32-bit word-swapped.
inline uint32_t be32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return _byteswap_ulong(v); }
inline uint16_t be16(const uint8_t* p) { return uint16_t((uint16_t(p[0]) << 8) | p[1]); }
inline float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

constexpr uint32_t G_ZBUFFER = 0x00000001u, G_SHADING_SMOOTH = 0x00000200u,
                   G_CULL_FRONT = 0x00001000u, G_CULL_BACK = 0x00002000u, G_FOG = 0x00010000u, G_LIGHTING = 0x00020000u;
constexpr uint32_t ZFAR_FILL = 0xFFFCu;

inline uint16_t pack5551(float r, float g, float b) {
    const uint16_t ri = uint16_t(clamp01(r) * 31.0f + 0.5f);
    const uint16_t gi = uint16_t(clamp01(g) * 31.0f + 0.5f);
    const uint16_t bi = uint16_t(clamp01(b) * 31.0f + 0.5f);
    return uint16_t((ri << 11) | (gi << 6) | (bi << 1) | 1u);
}
inline void unpack5551(uint16_t px, float& r, float& g, float& b) {
    r = float((px >> 11) & 0x1F) / 31.0f;
    g = float((px >> 6) & 0x1F) / 31.0f;
    b = float((px >> 1) & 0x1F) / 31.0f;
}
inline uint32_t bgra_from_5551(uint16_t px) {
    const uint32_t r = (px >> 11) & 0x1F, g = (px >> 6) & 0x1F, b = (px >> 1) & 0x1F;
    return 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
}
inline void rgba8_to_color(uint32_t rgba, float& r, float& g, float& b, float& a) {
    r = float((rgba >> 24) & 0xFF) / 255.0f; g = float((rgba >> 16) & 0xFF) / 255.0f;
    b = float((rgba >> 8) & 0xFF) / 255.0f;  a = float(rgba & 0xFF) / 255.0f;
}
inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }

inline int32_t float_to_fixed16(float v) {
    const float scaled = v * 65536.0f;
    int32_t i = static_cast<int32_t>(scaled);
    if (scaled < 0.0f && float(i) > scaled) --i;
    return i;
}
inline uint8_t channel8_to_5(uint32_t v) {
    const uint32_t r = (v + 4u) >> 3;
    return static_cast<uint8_t>(r > 31u ? 31u : r);
}

// Persistent scanline worker pool used by high-resolution triangle rasterization.
class ScanlinePool {
public:
    ScanlinePool() {
        const unsigned hc = std::thread::hardware_concurrency();
        const int workers = std::clamp(int(hc == 0 ? 2u : hc) - 1, 1, 7);
        workers_.reserve(static_cast<size_t>(workers));
        for (int i = 0; i < workers; ++i) workers_.emplace_back([this] { worker_loop(); });
    }
    ~ScanlinePool() {
        {
            std::lock_guard<std::mutex> lk(m_);
            stopping_ = true;
        }
        cv_.notify_all();
    }
    ScanlinePool(const ScanlinePool&) = delete;
    ScanlinePool& operator=(const ScanlinePool&) = delete;

    [[nodiscard]] int max_jobs() const { return static_cast<int>(workers_.size()) + 1; }

    void run(int job_count, const std::function<void(int)>& job) {
        if (job_count <= 1 || workers_.empty()) {
            for (int i = 0; i < job_count; ++i) job(i);
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_);
            job_ = &job;
            job_count_ = job_count;
            next_.store(0, std::memory_order_relaxed);
            finished_workers_ = 0;
            ++generation_;
        }
        cv_.notify_all();
        for (;;) {
            const int idx = next_.fetch_add(1, std::memory_order_relaxed);
            if (idx >= job_count) break;
            job(idx);
        }
        std::unique_lock<std::mutex> lk(m_);
        done_cv_.wait(lk, [&] { return finished_workers_ == static_cast<int>(workers_.size()); });
        job_ = nullptr;
    }

private:
    void worker_loop() {
        uint64_t seen = 0;
        for (;;) {
            const std::function<void(int)>* job = nullptr;
            int count = 0;
            {
                std::unique_lock<std::mutex> lk(m_);
                cv_.wait(lk, [&] { return generation_ != seen || stopping_; });
                if (stopping_) return;
                seen = generation_;
                job = job_;
                count = job_count_;
            }
            for (;;) {
                const int idx = next_.fetch_add(1, std::memory_order_relaxed);
                if (idx >= count) break;
                if (job) (*job)(idx);
            }
            {
                std::lock_guard<std::mutex> lk(m_);
                ++finished_workers_;
            }
            done_cv_.notify_one();
        }
    }

    std::vector<std::jthread> workers_;
    std::mutex m_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    const std::function<void(int)>* job_ = nullptr;
    int job_count_ = 0;
    std::atomic<int> next_{0};
    int finished_workers_ = 0;
    uint64_t generation_ = 0;
    bool stopping_ = false;
};

inline ScanlinePool& scanline_pool() {
    static ScanlinePool pool;
    return pool;
}
} // namespace

// ---------------------------------------------------------------------------------------------
// Hardware D3D11 rasterizer
// ---------------------------------------------------------------------------------------------
#ifdef _WIN32
struct F3dex2Renderer::GpuRenderer {
    template <typename T>
    using ComPtr = Microsoft::WRL::ComPtr<T>;

    struct GpuVertex {
        float x, y, z;
        float oow;
        float r, g, b, a;
        float so, to;
    };

    struct TileTexture {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        int w = 0, h = 0;
        int fmt = 0, siz = 0, pal = 0;
        uint64_t last_used = 0;
    };

    struct GpuConstants {
        float primColor[4]{};
        float envColor[4]{};
        float blendParams[4]{};
        int32_t rgbMux0[4]{};
        int32_t alphaMux0[4]{};
        int32_t rgbMux1[4]{};
        int32_t alphaMux1[4]{};
        int32_t tileMeta[3][4]{};
        int32_t tileWrap[3][4]{};
        int32_t tileDim[3][4]{};
        int32_t flags[4]{};
        float solidColor[4]{};
        float solidColor2[4]{};
        float fogColor[4]{};
        float fogParams[4]{};
    };

    struct TileKey {
        uint64_t content_hash = 0;
        uint32_t fmt = 0, siz = 0, pal = 0, cms = 0, cmt = 0, masks = 0, maskt = 0;
        uint32_t line = 0, tmem = 0, sl = 0, tl = 0, sh = 0, th = 0, ia = 0, tlut = 0;
        bool metaEqual(const TileKey& o) const noexcept {
            return fmt == o.fmt && siz == o.siz && pal == o.pal && cms == o.cms && cmt == o.cmt &&
                   masks == o.masks && maskt == o.maskt && line == o.line && tmem == o.tmem &&
                   sl == o.sl && tl == o.tl && sh == o.sh && th == o.th && ia == o.ia && tlut == o.tlut;
        }
        bool operator==(const TileKey& o) const noexcept { return content_hash == o.content_hash && metaEqual(o); }
    };
    struct TileKeyHash {
        size_t operator()(const TileKey& k) const noexcept {
            uint64_t h = k.content_hash ^ (uint64_t(k.fmt) << 1) ^ (uint64_t(k.siz) << 5) ^
                         (uint64_t(k.pal) << 9) ^ (uint64_t(k.masks) << 13) ^ (uint64_t(k.maskt) << 17) ^
                         (uint64_t(k.cms) << 21) ^ (uint64_t(k.cmt) << 23) ^ (uint64_t(k.tmem) << 25) ^
                         (uint64_t(k.line) << 34) ^ (uint64_t(k.sl) << 1) ^ (uint64_t(k.tl) << 13) ^
                         (uint64_t(k.sh) << 25) ^ (uint64_t(k.th) << 3) ^ (uint64_t(k.ia) << 7) ^ (uint64_t(k.tlut) << 11);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };

    struct GpuState {
        GpuConstants consts{};
        std::array<std::shared_ptr<TileTexture>, 3> tiles{};
        uint8_t depthMode = 0;
        bool blend = false;
        int scissor[4]{};
    };
    struct Batch {
        uint32_t first = 0;
        uint32_t count = 0;
        GpuState state;
    };
    struct ResolvedTile {
        uint64_t version = ~0ull;
        TileKey key;
        std::shared_ptr<TileTexture> tex;
    };

    F3dex2Renderer* owner_ = nullptr;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11InputLayout> input_layout_;
    ComPtr<ID3D11Buffer> cb_;
    ComPtr<ID3D11Buffer> vb_;
    ComPtr<ID3D11Texture2D> color_tex_;
    ComPtr<ID3D11ShaderResourceView> color_srv_;
    ComPtr<ID3D11RenderTargetView> color_rtv_;
    ComPtr<ID3D11Texture2D> depth_tex_;
    ComPtr<ID3D11DepthStencilView> depth_dsv_;
    ComPtr<ID3D11RasterizerState> raster_;
    ComPtr<ID3D11DepthStencilState> depth_states_[4];
    ComPtr<ID3D11BlendState> blend_opaque_;
    ComPtr<ID3D11BlendState> blend_alpha_;
    ComPtr<ID3D11ShaderResourceView> fallback_srv_;

    std::vector<GpuVertex> vertices_;
    std::vector<Batch> batches_;
    std::unordered_map<TileKey, std::shared_ptr<TileTexture>, TileKeyHash> cache_;
    std::array<ResolvedTile, 8> resolved_{};
    int scale_ = 1;
    int w_ = 0, h_ = 0;
    uint32_t vb_capacity_ = 0;
    uint64_t frame_index_ = 0;
    bool ready_ = false;
    bool pending_clear_ = false;
    float pending_clear_color_[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    std::string last_error_;

    GpuRenderer(F3dex2Renderer* owner, ID3D11Device* device, ID3D11DeviceContext* context)
        : owner_(owner), device_(device), context_(context) {
        scale_ = std::clamp(owner_->res_scale_, 1, 4);
        w_ = 320 * scale_;
        h_ = 240 * scale_;
    }

    [[nodiscard]] bool ready() const noexcept { return ready_; }

    static void copyColor(float dst[4], const F3dex2Renderer::Color& c) {
        dst[0] = c.r; dst[1] = c.g; dst[2] = c.b; dst[3] = c.a;
    }

    static void tileDims(const TileDesc& td, int& w, int& h) {
        const int slim = td.sh > td.sl ? ((td.sh - td.sl) >> 2) : 0;
        const int tlim = td.th > td.tl ? ((td.th - td.tl) >> 2) : 0;
        w = slim + 1;
        h = tlim + 1;
        if (td.masks) w = std::max(w, 1 << std::min<int>(td.masks, 9));
        if (td.maskt) h = std::max(h, 1 << std::min<int>(td.maskt, 9));
        w = std::clamp(w, 1, 512);
        h = std::clamp(h, 1, 512);
    }

    bool ensure_vb(uint32_t vertex_count) {
        if (vertex_count == 0) vertex_count = 1;
        if (vb_ && vertex_count <= vb_capacity_) return true;
        uint32_t cap = std::max<uint32_t>(65536u, vb_capacity_);
        while (cap < vertex_count) cap *= 2u;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = cap * static_cast<UINT>(sizeof(GpuVertex));
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ComPtr<ID3D11Buffer> fresh;
        if (FAILED(device_->CreateBuffer(&bd, nullptr, fresh.GetAddressOf()))) return false;
        vb_ = std::move(fresh);
        vb_capacity_ = cap;
        return true;
    }

    bool create_targets(int w, int h) {
        if (!device_ || w <= 0 || h <= 0) return false;
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        color_srv_.Reset(); color_rtv_.Reset(); color_tex_.Reset();
        depth_dsv_.Reset(); depth_tex_.Reset();

        D3D11_TEXTURE2D_DESC cd{};
        cd.Width = static_cast<UINT>(w);
        cd.Height = static_cast<UINT>(h);
        cd.MipLevels = 1;
        cd.ArraySize = 1;
        cd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        cd.SampleDesc.Count = 1;
        cd.SampleDesc.Quality = 0;
        cd.Usage = D3D11_USAGE_DEFAULT;
        cd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(device_->CreateTexture2D(&cd, nullptr, color_tex_.GetAddressOf()))) return false;
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = cd.Format;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(color_tex_.Get(), &sd, color_srv_.GetAddressOf()))) return false;
        if (FAILED(device_->CreateRenderTargetView(color_tex_.Get(), nullptr, color_rtv_.GetAddressOf()))) return false;
        const float clear[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        context_->ClearRenderTargetView(color_rtv_.Get(), clear);

        D3D11_TEXTURE2D_DESC dd{};
        dd.Width = static_cast<UINT>(w);
        dd.Height = static_cast<UINT>(h);
        dd.MipLevels = 1;
        dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.SampleDesc.Count = 1;
        dd.SampleDesc.Quality = 0;
        dd.Usage = D3D11_USAGE_DEFAULT;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        if (FAILED(device_->CreateTexture2D(&dd, nullptr, depth_tex_.GetAddressOf()))) return false;
        D3D11_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = dd.Format;
        dsvd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        dsvd.Texture2D.MipSlice = 0;
        if (FAILED(device_->CreateDepthStencilView(depth_tex_.Get(), &dsvd, depth_dsv_.GetAddressOf()))) return false;
        w_ = w; h_ = h;
        return true;
    }

    bool init() {
        if (!device_ || !context_ || !owner_) return false;
        static_assert(sizeof(GpuConstants) == 336, "GpuConstants layout mismatch with HLSL cbuffer");
        static_assert(sizeof(GpuVertex) == 40, "GpuVertex layout mismatch with input layout");

        static const char kHLSL[] = R"(
cbuffer Cb : register(b0) {
    float4 primColor;
    float4 envColor;
    float4 blendParams;
    int4 rgbMux0;
    int4 alphaMux0;
    int4 rgbMux1;
    int4 alphaMux1;
    int4 tileMeta[3];
    int4 tileWrap[3];
    int4 tileDim[3];
    int4 flags;
    float4 solidColor;
    float4 solidColor2;
    float4 fogColor;
    float4 fogParams;
};
Texture2D<float4> tex0 : register(t0);
Texture2D<float4> tex1 : register(t1);
Texture2D<float4> tex2 : register(t2);

struct VSIn { float3 pos : POSITION; float oow : TEXCOORD0; float4 col : COLOR0; float2 uv : TEXCOORD1; };
struct VSOut { float4 pos : SV_POSITION; float oow : TEXCOORD0; float4 col : COLOR0; float2 uv : TEXCOORD1; float fog : TEXCOORD2; };

VSOut VSMain(VSIn i) {
    VSOut o;
    o.pos = float4(i.pos, 1.0);
    o.oow = i.oow;
    o.col = i.col;
    o.uv = i.uv;
    o.fog = (fogParams.z > 0.5) ? clamp((i.pos.z * fogParams.x + fogParams.y) / 255.0, 0.0, 1.0) : 0.0;
    return o;
}

int wrapCoord(int c, int mask, int mode, int limit) {
    if ((mode & 2) != 0) { if (limit > 0 && c > limit) c = limit; if (c < 0) c = 0; }
    if (mask != 0) {
        int m = 1 << mask;
        if ((mode & 1) != 0 && (c & m) != 0) c = ~c;
        c = c & (m - 1);
    } else if (c < 0) {
        c = 0;
    }
    return c;
}

float4 loadTile(int which, int x, int y) {
    if (which == 1) return tex1.Load(int3(x, y, 0));
    if (which == 2) return tex2.Load(int3(x, y, 0));
    return tex0.Load(int3(x, y, 0));
}

float4 fetchWrapped(int which, int si, int ti, int4 meta, int4 wr, int4 dm) {
    int x = wrapCoord(si, meta.z, wr.x, wr.z);
    int y = wrapCoord(ti, meta.w, wr.y, wr.w);
    x = clamp(x, 0, dm.x - 1);
    y = clamp(y, 0, dm.y - 1);
    return loadTile(which, x, y);
}

float4 sampleTile(int which, float2 uv) {
    int4 meta = tileMeta[0];
    int4 wr = tileWrap[0];
    int4 dm = tileDim[0];
    if (which == 1) { meta = tileMeta[1]; wr = tileWrap[1]; dm = tileDim[1]; }
    else if (which == 2) { meta = tileMeta[2]; wr = tileWrap[2]; dm = tileDim[2]; }
    float sr = uv.x - float(meta.x) * 0.25;
    float tr = uv.y - float(meta.y) * 0.25;
    if (flags.y == 0) {
        int si = wrapCoord(int(floor(sr)), meta.z, wr.x, wr.z);
        int ti = wrapCoord(int(floor(tr)), meta.w, wr.y, wr.w);
        si = clamp(si, 0, dm.x - 1);
        ti = clamp(ti, 0, dm.y - 1);
        return loadTile(which, si, ti);
    }
    float us = sr - 0.5;
    float ut = tr - 0.5;
    float fs0 = floor(us);
    float ft0 = floor(ut);
    int s0 = int(fs0);
    int t0 = int(ft0);
    float fs = us - fs0;
    float ft = ut - ft0;
    float4 c00 = fetchWrapped(which, s0, t0, meta, wr, dm);
    float4 c10 = fetchWrapped(which, s0 + 1, t0, meta, wr, dm);
    float4 c01 = fetchWrapped(which, s0, t0 + 1, meta, wr, dm);
    if (fs + ft <= 1.0) {
        float w00 = 1.0 - fs - ft;
        return c00 * w00 + c10 * fs + c01 * ft;
    }
    float4 c11 = fetchWrapped(which, s0 + 1, t0 + 1, meta, wr, dm);
    float w11 = fs + ft - 1.0;
    float w10 = 1.0 - ft;
    float w01 = 1.0 - fs;
    return c11 * w11 + c10 * w10 + c01 * w01;
}

float3 pickRGB(int code, float4 comb, float4 t0, float4 t1, float4 shade) {
    if (code == 0) return comb.rgb;
    if (code == 1) return t0.rgb;
    if (code == 2) return t1.rgb;
    if (code == 3) return primColor.rgb;
    if (code == 4) return shade.rgb;
    if (code == 5) return envColor.rgb;
    return float3(0.0, 0.0, 0.0);
}

float pickA(int code, float4 comb, float4 t0, float4 t1, float4 shade) {
    if (code == 0) return comb.a;
    if (code == 1) return t0.a;
    if (code == 2) return t1.a;
    if (code == 3) return primColor.a;
    if (code == 4) return shade.a;
    if (code == 5) return envColor.a;
    if (code == 6) return 1.0;
    return 0.0;
}

float4 combineCycle(int4 rg, int4 al, float4 comb, float4 t0, float4 t1, float4 shade) {
    float3 A3 = (rg.x == 6) ? float3(1.0, 1.0, 1.0) : ((rg.x == 7) ? float3(0.5, 0.5, 0.5) : pickRGB(rg.x, comb, t0, t1, shade));
    float3 B3 = pickRGB(rg.y, comb, t0, t1, shade);
    float3 C3;
    int cc = rg.z;
    if (cc < 6) C3 = pickRGB(cc, comb, t0, t1, shade);
    else if (cc == 7) C3 = comb.aaa;
    else if (cc == 8) C3 = t0.aaa;
    else if (cc == 9) C3 = t1.aaa;
    else if (cc == 10) C3 = primColor.aaa;
    else if (cc == 11) C3 = shade.aaa;
    else if (cc == 12) C3 = envColor.aaa;
    else if (cc == 14) C3 = float3(blendParams.x, blendParams.x, blendParams.x);
    else C3 = float3(0.0, 0.0, 0.0);
    float3 D3 = (rg.w == 6) ? float3(1.0, 1.0, 1.0) : pickRGB(rg.w, comb, t0, t1, shade);
    float3 rgb = clamp((A3 - B3) * C3 + D3, 0.0, 1.0);
    float Aa = pickA(al.x, comb, t0, t1, shade);
    float Ba = pickA(al.y, comb, t0, t1, shade);
    float Da = pickA(al.w, comb, t0, t1, shade);
    float Ca;
    int ac = al.z;
    if (ac == 1) Ca = t0.a;
    else if (ac == 2) Ca = t1.a;
    else if (ac == 3) Ca = primColor.a;
    else if (ac == 4) Ca = shade.a;
    else if (ac == 5) Ca = envColor.a;
    else if (ac == 6) Ca = blendParams.x;
    else Ca = 0.0;
    float alpha = clamp((Aa - Ba) * Ca + Da, 0.0, 1.0);
    return float4(rgb, alpha);
}

float4 runCombiner(float2 uv, float4 shade) {
    float4 t0 = sampleTile(0, uv);
    float4 zero = float4(0.0, 0.0, 0.0, 0.0);
    if (flags.z == 0) return combineCycle(rgbMux0, alphaMux0, zero, t0, t0, shade);
    float4 t1 = (flags.w != 0) ? sampleTile(1, uv) : t0;
    float4 comb = combineCycle(rgbMux0, alphaMux0, zero, t0, t1, shade);
    float4 t2 = (flags.w != 0) ? sampleTile(2, uv) : t1;
    return combineCycle(rgbMux1, alphaMux1, comb, t1, t2, shade);
}

float q5(float c) {
    int v = int(clamp(c, 0.0, 1.0) * 31.0 + 0.5);
    return float((v << 3) | (v >> 2)) / 255.0;
}

float4 PSMain(VSOut i) : SV_Target {
    int mode = flags.x;
    if (mode == 2) {
        float4 c = solidColor;
        return float4(q5(c.r), q5(c.g), q5(c.b), c.a);
    }
    if (mode == 3) {
        int px = int(floor(i.pos.x));
        int sc = max(1, int(blendParams.z + 0.5));
        float4 c = ((px / sc) & 1) != 0 ? solidColor2 : solidColor;
        return float4(q5(c.r), q5(c.g), q5(c.b), 1.0);
    }
    float2 uv = (abs(i.oow) > 1e-12) ? (i.uv / i.oow) : float2(0.0, 0.0);
    float4 res;
    if (mode == 1) res = sampleTile(0, uv);
    else res = runCombiner(uv, i.col);
    if (fogParams.z > 0.5 && fogParams.w > 0.5) res.rgb = lerp(res.rgb, fogColor.rgb, i.fog);
    if (res.a < blendParams.y) discard;
    return float4(q5(res.r), q5(res.g), q5(res.b), res.a);
}
)";

        ComPtr<ID3DBlob> vs_blob, ps_blob, err_blob;
        HRESULT hr = D3DCompile(kHLSL, std::strlen(kHLSL), "f3d_gpu.hlsl", nullptr, nullptr,
                                "VSMain", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                vs_blob.GetAddressOf(), err_blob.GetAddressOf());
        if (FAILED(hr) || !vs_blob) {
            last_error_ = "VS compile failed";
            if (err_blob) last_error_ += std::string(": ") + static_cast<const char*>(err_blob->GetBufferPointer());
            return false;
        }
        err_blob.Reset();
        hr = D3DCompile(kHLSL, std::strlen(kHLSL), "f3d_gpu.hlsl", nullptr, nullptr,
                        "PSMain", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                        ps_blob.GetAddressOf(), err_blob.GetAddressOf());
        if (FAILED(hr) || !ps_blob) {
            last_error_ = "PS compile failed";
            if (err_blob) last_error_ += std::string(": ") + static_cast<const char*>(err_blob->GetBufferPointer());
            return false;
        }
        if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, vs_.GetAddressOf()))) { last_error_ = "CreateVertexShader failed"; return false; }
        if (FAILED(device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, ps_.GetAddressOf()))) { last_error_ = "CreatePixelShader failed"; return false; }

        const D3D11_INPUT_ELEMENT_DESC elems[] = {
            { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 0, DXGI_FORMAT_R32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
            { "TEXCOORD", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 32, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        };
        if (FAILED(device_->CreateInputLayout(elems, 4, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), input_layout_.GetAddressOf()))) return false;

        D3D11_BUFFER_DESC cbd{};
        cbd.ByteWidth = sizeof(GpuConstants);
        cbd.Usage = D3D11_USAGE_DYNAMIC;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&cbd, nullptr, cb_.GetAddressOf()))) return false;
        if (!ensure_vb(65536u)) return false;

        D3D11_RASTERIZER_DESC rd{};
        rd.FillMode = D3D11_FILL_SOLID;
        rd.CullMode = D3D11_CULL_NONE;
        rd.FrontCounterClockwise = FALSE;
        rd.DepthBias = 0;
        rd.SlopeScaledDepthBias = 0.0f;
        rd.DepthBiasClamp = 0.0f;
        rd.DepthClipEnable = TRUE;
        rd.ScissorEnable = TRUE;
        rd.MultisampleEnable = FALSE;
        rd.AntialiasedLineEnable = FALSE;
        if (FAILED(device_->CreateRasterizerState(&rd, raster_.GetAddressOf()))) return false;

        for (int i = 0; i < 4; ++i) {
            const bool ztest = (i & 1) != 0;
            const bool zupd = (i & 2) != 0;
            D3D11_DEPTH_STENCIL_DESC dsd{};
            dsd.DepthEnable = ztest || zupd;
            dsd.DepthWriteMask = zupd ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
            dsd.DepthFunc = ztest ? D3D11_COMPARISON_LESS_EQUAL : D3D11_COMPARISON_ALWAYS;
            dsd.StencilEnable = FALSE;
            if (FAILED(device_->CreateDepthStencilState(&dsd, depth_states_[i].GetAddressOf()))) return false;
        }

        D3D11_BLEND_DESC bd{};
        bd.RenderTarget[0].BlendEnable = FALSE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
        bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
        if (FAILED(device_->CreateBlendState(&bd, blend_opaque_.GetAddressOf()))) return false;
        bd.RenderTarget[0].BlendEnable = TRUE;
        bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
        bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
        bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
        if (FAILED(device_->CreateBlendState(&bd, blend_alpha_.GetAddressOf()))) return false;

        {
            const uint8_t white[4] = { 255, 255, 255, 255 };
            D3D11_TEXTURE2D_DESC td{};
            td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = white; init.SysMemPitch = 4;
            ComPtr<ID3D11Texture2D> fbtex;
            if (FAILED(device_->CreateTexture2D(&td, &init, fbtex.GetAddressOf()))) return false;
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(fbtex.Get(), &sd, fallback_srv_.GetAddressOf()))) return false;
        }

        if (!create_targets(w_, h_)) return false;
        ready_ = true;
        return true;
    }

    uint64_t hashTmem(const TileKey& key) const {
        uint64_t h = 14695981039346656037ull;
        for (uint8_t b : owner_->tmem_) { h ^= b; h *= 1099511628211ull; }
        auto mix = [&](uint32_t v) {
            h ^= v & 0xFFu; h *= 1099511628211ull;
            h ^= (v >> 8) & 0xFFu; h *= 1099511628211ull;
            h ^= (v >> 16) & 0xFFu; h *= 1099511628211ull;
            h ^= (v >> 24) & 0xFFu; h *= 1099511628211ull;
        };
        mix(key.fmt); mix(key.siz); mix(key.pal); mix(key.cms); mix(key.cmt); mix(key.masks); mix(key.maskt);
        mix(key.line); mix(key.tmem); mix(key.sl); mix(key.tl); mix(key.sh); mix(key.th); mix(key.ia); mix(key.tlut);
        return h;
    }

    std::shared_ptr<TileTexture> resolveTile(int idx) {
        idx &= 7;
        const TileDesc& td = owner_->tiles_[idx];
        const int slim = td.sh > td.sl ? ((td.sh - td.sl) >> 2) : 0;
        const int tlim = td.th > td.tl ? ((td.th - td.tl) >> 2) : 0;
        TileKey key{};
        key.fmt = td.fmt; key.siz = td.siz; key.pal = td.pal; key.cms = td.cms; key.cmt = td.cmt;
        key.masks = td.masks; key.maskt = td.maskt; key.line = td.line; key.tmem = td.tmem;
        key.sl = td.sl; key.tl = td.tl; key.sh = td.sh; key.th = td.th;
        key.ia = (owner_->other_h_ >> 14) & 3u;
        key.tlut = owner_->tlut_base_;
        (void)slim; (void)tlim;

        ResolvedTile& res = resolved_[idx];
        if (res.version == owner_->tmem_version_ && res.key.metaEqual(key)) return res.tex;

        key.content_hash = hashTmem(key);
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            it->second->last_used = frame_index_;
            res.version = owner_->tmem_version_;
            res.key = key;
            res.tex = it->second;
            return res.tex;
        }

        int tw = 1, th = 1;
        tileDims(td, tw, th);
        std::vector<uint8_t> rgba(size_t(tw) * size_t(th) * 4u);
        for (int y = 0; y < th; ++y) {
            for (int x = 0; x < tw; ++x) {
                const Color c = owner_->fetch_texel(td, x, y);
                uint8_t* p = rgba.data() + (size_t(y) * size_t(tw) + size_t(x)) * 4u;
                p[0] = uint8_t(std::clamp(c.r, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[1] = uint8_t(std::clamp(c.g, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[2] = uint8_t(std::clamp(c.b, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[3] = uint8_t(std::clamp(c.a, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
        D3D11_TEXTURE2D_DESC tdsc{};
        tdsc.Width = static_cast<UINT>(tw);
        tdsc.Height = static_cast<UINT>(th);
        tdsc.MipLevels = 1;
        tdsc.ArraySize = 1;
        tdsc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tdsc.SampleDesc.Count = 1;
        tdsc.SampleDesc.Quality = 0;
        tdsc.Usage = D3D11_USAGE_IMMUTABLE;
        tdsc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{};
        init.pSysMem = rgba.data();
        init.SysMemPitch = static_cast<UINT>(tw * 4);
        auto tex = std::make_shared<TileTexture>();
        tex->w = tw; tex->h = th; tex->last_used = frame_index_;
        tex->fmt = td.fmt; tex->siz = td.siz; tex->pal = td.pal;
        if (FAILED(device_->CreateTexture2D(&tdsc, &init, tex->tex.GetAddressOf()))) tex.reset();
        if (tex) {
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(tex->tex.Get(), &sd, tex->srv.GetAddressOf()))) tex.reset();
        }
        if (tex) {
            cache_[key] = tex;
            while (cache_.size() > 128u) {
                auto victim = cache_.begin();
                for (auto ci = cache_.begin(); ci != cache_.end(); ++ci) {
                    if (ci->second->last_used < victim->second->last_used) victim = ci;
                }
                cache_.erase(victim);
            }
        }
        res.version = owner_->tmem_version_;
        res.key = key;
        res.tex = tex;
        return tex;
    }

    void fillTileConstants(GpuConstants& c, int tileIdx, int slot) {
        const TileDesc& td = owner_->tiles_[tileIdx & 7];
        const int slim = td.sh > td.sl ? ((td.sh - td.sl) >> 2) : 0;
        const int tlim = td.th > td.tl ? ((td.th - td.tl) >> 2) : 0;
        int tw = 1, th = 1;
        tileDims(td, tw, th);
        c.tileMeta[slot][0] = td.sl; c.tileMeta[slot][1] = td.tl;
        c.tileMeta[slot][2] = td.masks; c.tileMeta[slot][3] = td.maskt;
        c.tileWrap[slot][0] = td.cms; c.tileWrap[slot][1] = td.cmt;
        c.tileWrap[slot][2] = slim; c.tileWrap[slot][3] = tlim;
        c.tileDim[slot][0] = tw; c.tileDim[slot][1] = th;
        c.tileDim[slot][2] = 0; c.tileDim[slot][3] = 0;
    }

    void fillBaseConstants(GpuConstants& c) {
        float r, g, b, a;
        rgba8_to_color(owner_->prim_color_, r, g, b, a);
        c.primColor[0] = r; c.primColor[1] = g; c.primColor[2] = b; c.primColor[3] = a;
        rgba8_to_color(owner_->env_color_, r, g, b, a);
        c.envColor[0] = r; c.envColor[1] = g; c.envColor[2] = b; c.envColor[3] = a;
        c.blendParams[0] = owner_->prim_lodfrac_;
        c.blendParams[2] = float(scale_);
        rgba8_to_color(owner_->fog_color_, r, g, b, a);
        c.fogColor[0] = r; c.fogColor[1] = g; c.fogColor[2] = b; c.fogColor[3] = a;
        c.fogParams[0] = float(owner_->fog_mul_);
        c.fogParams[1] = float(owner_->fog_off_);
        c.fogParams[2] = (owner_->geom_ & G_FOG) ? 1.0f : 0.0f;
        c.fogParams[3] = owner_->fog_blend_selected() ? 1.0f : 0.0f;
        for (int i = 0; i < 4; ++i) {
            c.rgbMux0[i] = owner_->mux_.rgb[0][i];
            c.alphaMux0[i] = owner_->mux_.alpha[0][i];
            c.rgbMux1[i] = owner_->mux_.rgb[1][i];
            c.alphaMux1[i] = owner_->mux_.alpha[1][i];
        }
    }

    GpuState makeTriangleState(bool bilerp_state) {
        GpuState st{};
        fillBaseConstants(st.consts);
        const bool two = owner_->cycle_type() == 1;
        const bool mux_t1 = two && owner_->mux_t1_;
        const int tile = owner_->tex_tile_ & 7;
        st.tiles[0] = resolveTile(tile);
        st.tiles[1] = mux_t1 ? resolveTile((tile + 1) & 7) : st.tiles[0];
        st.tiles[2] = mux_t1 ? resolveTile((tile + 2) & 7) : st.tiles[0];
        fillTileConstants(st.consts, tile, 0);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 1) & 7) : tile, 1);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 2) & 7) : tile, 2);
        st.consts.flags[0] = 0;
        st.consts.flags[1] = owner_->use_bilerp(bilerp_state) ? 1 : 0;
        st.consts.flags[2] = two ? 1 : 0;
        st.consts.flags[3] = mux_t1 ? 1 : 0;
        const uint32_t ol = owner_->other_l_;
        float cut = 0.0f;
        if ((ol & 3u) != 0) {
            cut = float(owner_->blend_color_ & 0xFFu) / 255.0f;
            if (cut < 0.25f) cut = 0.25f;
        } else if (ol & 0x3000u) {
            cut = 0.5f;
        }
        const bool force_bl = (ol & 0x4000u) != 0;
        if (force_bl) cut = std::max(cut, 0.004f);
        st.consts.blendParams[1] = cut;
        st.blend = force_bl;
        const bool ztest = (owner_->geom_ & G_ZBUFFER) && (ol & 0x10u);
        const bool zupd = (owner_->geom_ & G_ZBUFFER) && (ol & 0x20u);
        st.depthMode = uint8_t((ztest ? 1 : 0) | (zupd ? 2 : 0));
        st.scissor[0] = std::clamp(owner_->sc_x0_, 0, w_);
        st.scissor[1] = std::clamp(owner_->sc_y0_, 0, h_);
        st.scissor[2] = std::clamp(owner_->sc_x1_, 0, w_);
        st.scissor[3] = std::clamp(owner_->sc_y1_, 0, h_);
        return st;
    }

    GpuState makeTexRectState(int tile, bool copy, bool bilerp_state) {
        GpuState st{};
        fillBaseConstants(st.consts);
        const bool two = owner_->cycle_type() == 1;
        const bool mux_t1 = !copy && two && owner_->mux_t1_;
        tile &= 7;
        st.tiles[0] = resolveTile(tile);
        st.tiles[1] = mux_t1 ? resolveTile((tile + 1) & 7) : st.tiles[0];
        st.tiles[2] = mux_t1 ? resolveTile((tile + 2) & 7) : st.tiles[0];
        fillTileConstants(st.consts, tile, 0);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 1) & 7) : tile, 1);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 2) & 7) : tile, 2);
        st.consts.flags[0] = copy ? 1 : 0;
        st.consts.flags[1] = owner_->use_bilerp(bilerp_state) ? 1 : 0;
        st.consts.flags[2] = two ? 1 : 0;
        st.consts.flags[3] = mux_t1 ? 1 : 0;
        const uint32_t ol = owner_->other_l_;
        const bool force_bl = (ol & 0x4000u) != 0;
        float cut = 0.0f;
        if (copy) cut = 0.5f;
        else if ((ol & 3u) != 0 || (ol & 0x3000u) != 0) cut = 0.5f;
        else if (force_bl) cut = 0.004f;
        st.consts.blendParams[1] = cut;
        st.blend = force_bl;
        st.depthMode = 0;
        st.scissor[0] = 0; st.scissor[1] = 0; st.scissor[2] = w_; st.scissor[3] = h_;
        return st;
    }

    GpuState makeFillState(bool checker) {
        GpuState st{};
        if (checker) {
            const uint16_t hi = uint16_t(owner_->fill_color_ >> 16), lo = uint16_t(owner_->fill_color_);
            float r, g, b;
            unpack5551(hi, r, g, b);
            st.consts.solidColor[0] = r; st.consts.solidColor[1] = g; st.consts.solidColor[2] = b; st.consts.solidColor[3] = 1.0f;
            unpack5551(lo, r, g, b);
            st.consts.solidColor2[0] = r; st.consts.solidColor2[1] = g; st.consts.solidColor2[2] = b; st.consts.solidColor2[3] = 1.0f;
            st.consts.flags[0] = 3;
            st.consts.flags[1] = 0;
            st.consts.flags[2] = 0;
            st.consts.flags[3] = 0;
            st.consts.blendParams[2] = float(scale_);
            st.consts.blendParams[1] = 0.0f;
            st.blend = false;
        } else {
            Color out = owner_->run_combiner(Color{0.0f, 0.0f, 0.0f, 1.0f}, 0.0f, 0.0f, 0, false);
            st.blend = (owner_->other_l_ & 0x4000u) != 0;
            if (st.blend) out.a = owner_->rdp_blend_alpha(out.a);
            copyColor(st.consts.solidColor, out);
            copyColor(st.consts.solidColor2, out);
            st.consts.flags[0] = 2;
            st.consts.flags[1] = 0;
            st.consts.flags[2] = 0;
            st.consts.flags[3] = 0;
            st.consts.blendParams[1] = 0.0f;
            st.consts.blendParams[2] = float(scale_);
        }
        st.depthMode = 0;
        st.scissor[0] = 0; st.scissor[1] = 0; st.scissor[2] = w_; st.scissor[3] = h_;
        return st;
    }

    static bool sameState(const GpuState& a, const GpuState& b) {
        if (a.depthMode != b.depthMode || a.blend != b.blend) return false;
        if (std::memcmp(a.scissor, b.scissor, sizeof(a.scissor)) != 0) return false;
        if (std::memcmp(&a.consts, &b.consts, sizeof(GpuConstants)) != 0) return false;
        return a.tiles[0] == b.tiles[0] && a.tiles[1] == b.tiles[1] && a.tiles[2] == b.tiles[2];
    }

    GpuVertex makeVertex(const SVtx& v) const {
        GpuVertex g{};
        g.x = (v.x / float(w_)) * 2.0f - 1.0f;
        g.y = 1.0f - (v.y / float(h_)) * 2.0f;
        g.z = v.z;
        g.oow = v.oow;
        g.r = v.r; g.g = v.g; g.b = v.b; g.a = v.a;
        g.so = v.so; g.to = v.to;
        return g;
    }

    GpuVertex quadVertex(float sx, float sy, float s, float t) const {
        GpuVertex g{};
        g.x = (sx / float(w_)) * 2.0f - 1.0f;
        g.y = 1.0f - (sy / float(h_)) * 2.0f;
        g.z = 0.0f; g.oow = 1.0f;
        g.r = g.g = g.b = g.a = 1.0f;
        g.so = s; g.to = t;
        return g;
    }

    void addBatch(const GpuState& st) {
        if (batches_.empty() || !sameState(batches_.back().state, st)) {
            Batch b;
            b.first = static_cast<uint32_t>(vertices_.size());
            b.count = 0;
            b.state = st;
            batches_.push_back(std::move(b));
        }
    }

    void appendTriangle(const SVtx& a, const SVtx& b, const SVtx& c) {
        const bool bilerp_state = ((owner_->other_h_ >> 12) & 3u) != 0;
        const GpuState st = makeTriangleState(bilerp_state);
        addBatch(st);
        vertices_.push_back(makeVertex(a));
        vertices_.push_back(makeVertex(b));
        vertices_.push_back(makeVertex(c));
        batches_.back().count += 3;
    }

    void appendQuad(const GpuState& st, const GpuVertex& a, const GpuVertex& b, const GpuVertex& c, const GpuVertex& d) {
        addBatch(st);
        vertices_.push_back(a); vertices_.push_back(b); vertices_.push_back(c);
        vertices_.push_back(a); vertices_.push_back(c); vertices_.push_back(d);
        batches_.back().count += 6;
    }

    void appendTexRect(int x0, int y0, int xs, int ys, int xe, int ye, bool flip, bool copy,
                       int32_t base_s_fx, int32_t base_t_fx, int32_t step_s_fx, int32_t step_t_fx,
                       int tile, bool bilerp_state) {
        const GpuState st = makeTexRectState(tile, copy, bilerp_state);
        const float bs = float(base_s_fx) / 65536.0f;
        const float bt = float(base_t_fx) / 65536.0f;
        const float ss = float(step_s_fx) / 65536.0f;
        const float stp = float(step_t_fx) / 65536.0f;
        auto uvAt = [&](float sx, float sy) -> std::array<float, 2> {
            const float dx = sx - float(x0) - 0.5f;
            const float dy = sy - float(y0) - 0.5f;
            if (flip) return { bs + dy * stp, bt + dx * ss };
            return { bs + dx * ss, bt + dy * stp };
        };
        const auto u00 = uvAt(float(xs), float(ys));
        const auto u10 = uvAt(float(xe), float(ys));
        const auto u11 = uvAt(float(xe), float(ye));
        const auto u01 = uvAt(float(xs), float(ye));
        const GpuVertex p00 = quadVertex(float(xs), float(ys), u00[0], u00[1]);
        const GpuVertex p10 = quadVertex(float(xe), float(ys), u10[0], u10[1]);
        const GpuVertex p11 = quadVertex(float(xe), float(ye), u11[0], u11[1]);
        const GpuVertex p01 = quadVertex(float(xs), float(ye), u01[0], u01[1]);
        appendQuad(st, p00, p10, p11, p01);
    }

    void appendFill(int xs, int ys, int xe, int ye, bool checker) {
        const GpuState st = makeFillState(checker);
        const GpuVertex p00 = quadVertex(float(xs), float(ys), 0.0f, 0.0f);
        const GpuVertex p10 = quadVertex(float(xe), float(ys), 0.0f, 0.0f);
        const GpuVertex p11 = quadVertex(float(xe), float(ye), 0.0f, 0.0f);
        const GpuVertex p01 = quadVertex(float(xs), float(ye), 0.0f, 0.0f);
        appendQuad(st, p00, p10, p11, p01);
    }

    void appendSolidColor(int xs, int ys, int xe, int ye, const Color& c) {
        GpuState st{};
        copyColor(st.consts.solidColor, c);
        copyColor(st.consts.solidColor2, c);
        st.consts.flags[0] = 2;
        st.consts.blendParams[1] = 0.0f;
        st.consts.blendParams[2] = float(scale_);
        st.blend = false;
        st.depthMode = 0;
        st.scissor[0] = 0; st.scissor[1] = 0; st.scissor[2] = w_; st.scissor[3] = h_;
        const GpuVertex p00 = quadVertex(float(xs), float(ys), 0.0f, 0.0f);
        const GpuVertex p10 = quadVertex(float(xe), float(ys), 0.0f, 0.0f);
        const GpuVertex p11 = quadVertex(float(xe), float(ye), 0.0f, 0.0f);
        const GpuVertex p01 = quadVertex(float(xs), float(ye), 0.0f, 0.0f);
        appendQuad(st, p00, p10, p11, p01);
    }

    bool clearFullTarget(const F3dex2Renderer::Color& c) {
        if (!batches_.empty() || !vertices_.empty()) return false;
        pending_clear_ = true;
        pending_clear_color_[0] = c.r; pending_clear_color_[1] = c.g;
        pending_clear_color_[2] = c.b; pending_clear_color_[3] = c.a;
        return true;
    }

    void beginFrame() {
        ++frame_index_;
        vertices_.clear();
        batches_.clear();
        pending_clear_ = false;
        if (vertices_.capacity() < 8192u) vertices_.reserve(8192u);
    }

    void finishFrame() {
        const bool has_geometry = !batches_.empty() && !vertices_.empty();
        if (!has_geometry && !pending_clear_) {
            vertices_.clear();
            batches_.clear();
            return;
        }
        if (!color_rtv_ || !depth_dsv_) {
            if (!create_targets(320 * scale_, 240 * scale_)) { vertices_.clear(); batches_.clear(); pending_clear_ = false; return; }
        }
        if (has_geometry && !ensure_vb(static_cast<uint32_t>(vertices_.size()))) { vertices_.clear(); batches_.clear(); pending_clear_ = false; return; }

        ID3D11RenderTargetView* rtv = color_rtv_.Get();
        ID3D11DepthStencilView* dsv = depth_dsv_.Get();
        context_->OMSetRenderTargets(1, &rtv, dsv);
        if (pending_clear_) {
            context_->ClearRenderTargetView(rtv, pending_clear_color_);
            pending_clear_ = false;
        }
        context_->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f; vp.TopLeftY = 0.0f;
        vp.Width = float(w_); vp.Height = float(h_);
        vp.MinDepth = 0.0f; vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);
        context_->RSSetState(raster_.Get());
        if (!has_geometry) {
            vertices_.clear();
            batches_.clear();
            return;
        }

        D3D11_MAPPED_SUBRESOURCE vbmap{};
        if (FAILED(context_->Map(vb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &vbmap))) {
            vertices_.clear(); batches_.clear(); return;
        }
        std::memcpy(vbmap.pData, vertices_.data(), vertices_.size() * sizeof(GpuVertex));
        context_->Unmap(vb_.Get(), 0);

        ID3D11Buffer* vbb = vb_.Get();
        UINT stride = sizeof(GpuVertex), offset = 0;
        context_->IASetInputLayout(input_layout_.Get());
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->IASetVertexBuffers(0, 1, &vbb, &stride, &offset);
        ID3D11VertexShader* vs = vs_.Get();
        ID3D11PixelShader* ps = ps_.Get();
        context_->VSSetShader(vs, nullptr, 0);
        context_->PSSetShader(ps, nullptr, 0);
        ID3D11Buffer* cb = cb_.Get();
        context_->VSSetConstantBuffers(0, 1, &cb);
        context_->PSSetConstantBuffers(0, 1, &cb);

        const float blend_factor[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        for (const auto& batch : batches_) {
            if (batch.count == 0) continue;
            D3D11_MAPPED_SUBRESOURCE cbm{};
            if (FAILED(context_->Map(cb_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &cbm))) continue;
            std::memcpy(cbm.pData, &batch.state.consts, sizeof(GpuConstants));
            context_->Unmap(cb_.Get(), 0);
            context_->OMSetDepthStencilState(depth_states_[batch.state.depthMode & 3].Get(), 0);
            context_->OMSetBlendState((batch.state.blend ? blend_alpha_ : blend_opaque_).Get(), blend_factor, 0xFFFFFFFFu);
            D3D11_RECT rc{};
            rc.left = batch.state.scissor[0]; rc.top = batch.state.scissor[1];
            rc.right = batch.state.scissor[2]; rc.bottom = batch.state.scissor[3];
            context_->RSSetScissorRects(1, &rc);
            ID3D11ShaderResourceView* srvs[3];
            for (int i = 0; i < 3; ++i) {
                srvs[i] = (batch.state.tiles[i] && batch.state.tiles[i]->srv) ? batch.state.tiles[i]->srv.Get() : fallback_srv_.Get();
            }
            context_->PSSetShaderResources(0, 3, srvs);
            context_->Draw(batch.count, batch.first);
        }
        vertices_.clear();
        batches_.clear();
    }

    void resize(int scale) {
        scale = std::clamp(scale, 1, 3);
        const int nw = 320 * scale, nh = 240 * scale;
        scale_ = scale;
        vertices_.clear();
        batches_.clear();
        pending_clear_ = false;
        resolved_ = {};
        if (!ready_) { w_ = nw; h_ = nh; return; }
        if (nw == w_ && nh == h_ && color_tex_) return;
        create_targets(nw, nh);
    }

    bool present(Win32Display& display) {
        if (!ready_ || !color_srv_) return false;
        return display.present_d3d11_texture(color_srv_.Get(), w_, h_);
    }
};

#else
#ifndef GL_GLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#endif
#include <SDL3/SDL_opengl.h>

struct F3dex2Renderer::GpuRenderer {
    struct GpuVertex { float x, y, z, oow, r, g, b, a, so, to; };

    struct TileTexture {
        GLuint tex = 0;
        int w = 0, h = 0, fmt = 0, siz = 0, pal = 0;
        uint64_t last_used = 0;
        ~TileTexture() { if (tex) glDeleteTextures(1, &tex); }
    };

    struct GpuConstants {
        float primColor[4]{}, envColor[4]{}, blendParams[4]{};
        int32_t rgbMux0[4]{}, alphaMux0[4]{}, rgbMux1[4]{}, alphaMux1[4]{};
        int32_t tileMeta[3][4]{}, tileWrap[3][4]{}, tileDim[3][4]{}, flags[4]{};
        float solidColor[4]{}, solidColor2[4]{}, fogColor[4]{}, fogParams[4]{};
    };

    struct TileKey {
        uint64_t content_hash = 0;
        uint32_t fmt = 0, siz = 0, pal = 0, cms = 0, cmt = 0, masks = 0, maskt = 0;
        uint32_t line = 0, tmem = 0, sl = 0, tl = 0, sh = 0, th = 0, ia = 0, tlut = 0;
        bool metaEqual(const TileKey& o) const noexcept {
            return fmt == o.fmt && siz == o.siz && pal == o.pal && cms == o.cms && cmt == o.cmt &&
                   masks == o.masks && maskt == o.maskt && line == o.line && tmem == o.tmem &&
                   sl == o.sl && tl == o.tl && sh == o.sh && th == o.th && ia == o.ia && tlut == o.tlut;
        }
        bool operator==(const TileKey& o) const noexcept { return content_hash == o.content_hash && metaEqual(o); }
    };
    struct TileKeyHash {
        size_t operator()(const TileKey& k) const noexcept {
            uint64_t h = k.content_hash ^ (uint64_t(k.fmt) << 1) ^ (uint64_t(k.siz) << 5) ^
                         (uint64_t(k.pal) << 9) ^ (uint64_t(k.masks) << 13) ^ (uint64_t(k.maskt) << 17) ^
                         (uint64_t(k.cms) << 21) ^ (uint64_t(k.cmt) << 23) ^ (uint64_t(k.tmem) << 25) ^
                         (uint64_t(k.line) << 34) ^ (uint64_t(k.sl) << 1) ^ (uint64_t(k.tl) << 13) ^
                         (uint64_t(k.sh) << 25) ^ (uint64_t(k.th) << 3) ^ (uint64_t(k.ia) << 7) ^ (uint64_t(k.tlut) << 11);
            return static_cast<size_t>(h ^ (h >> 32));
        }
    };

    struct GpuState {
        GpuConstants consts{};
        std::array<std::shared_ptr<TileTexture>, 3> tiles{};
        uint8_t depthMode = 0;
        bool blend = false;
        int scissor[4]{};
    };
    struct Batch { uint32_t first = 0, count = 0; GpuState state; };
    struct ResolvedTile { uint64_t version = ~0ull; TileKey key; std::shared_ptr<TileTexture> tex; };

    F3dex2Renderer* owner_ = nullptr;
    int scale_ = 1, w_ = 320, h_ = 240;
    bool ready_ = false, pending_clear_ = false;
    uint64_t frame_index_ = 0;
    float pending_clear_color_[4]{0.f, 0.f, 0.f, 1.f};
    std::vector<GpuVertex> vertices_;
    std::vector<Batch> batches_;
    std::unordered_map<TileKey, std::shared_ptr<TileTexture>, TileKeyHash> cache_;
    std::array<ResolvedTile, 8> resolved_{};
    GLuint prog_ = 0, vao_ = 0, vbo_ = 0, ubo_ = 0, fbo_ = 0, color_tex_ = 0, depth_rbo_ = 0, fallback_tex_ = 0;
    size_t vbo_cap_ = 0;
    std::string last_error_;

    explicit GpuRenderer(F3dex2Renderer* owner) : owner_(owner) {}
    ~GpuRenderer() {
        cache_.clear();
        if (fallback_tex_) glDeleteTextures(1, &fallback_tex_);
        if (depth_rbo_) glDeleteRenderbuffers(1, &depth_rbo_);
        if (color_tex_) glDeleteTextures(1, &color_tex_);
        if (fbo_) glDeleteFramebuffers(1, &fbo_);
        if (ubo_) glDeleteBuffers(1, &ubo_);
        if (vbo_) glDeleteBuffers(1, &vbo_);
        if (vao_) glDeleteVertexArrays(1, &vao_);
        if (prog_) glDeleteProgram(prog_);
    }

    bool ready() const noexcept { return ready_; }

    static GLuint compileShader(GLenum type, const char* src) {
        GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[1024]{};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[GL33-F3DEX2] Shader error: %s\n", log);
            glDeleteShader(sh);
            return 0;
        }
        return sh;
    }

    bool create_targets(int nw, int nh) {
        w_ = nw; h_ = nh;
        if (!fbo_) glGenFramebuffers(1, &fbo_);
        if (!color_tex_) glGenTextures(1, &color_tex_);
        if (!depth_rbo_) glGenRenderbuffers(1, &depth_rbo_);
        glBindTexture(GL_TEXTURE_2D, color_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w_, h_, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glBindRenderbuffer(GL_RENDERBUFFER, depth_rbo_);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, w_, h_);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color_tex_, 0);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth_rbo_);
        bool ok = (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return ok;
    }

    bool init() {
        static const char* kVS = R"(#version 330 core
layout(location=0) in vec3 inPos;
layout(location=1) in float inOow;
layout(location=2) in vec4 inCol;
layout(location=3) in vec2 inUv;
layout(std140) uniform Cb {
    vec4 primColor; vec4 envColor; vec4 blendParams;
    ivec4 rgbMux0; ivec4 alphaMux0; ivec4 rgbMux1; ivec4 alphaMux1;
    ivec4 tileMeta[3]; ivec4 tileWrap[3]; ivec4 tileDim[3]; ivec4 flags;
    vec4 solidColor; vec4 solidColor2; vec4 fogColor; vec4 fogParams;
};
out float vOow; out vec4 vCol; out vec2 vUv; out float vFog;
void main() {
    gl_Position = vec4(inPos, 1.0);
    vOow = inOow; vCol = inCol; vUv = inUv;
    vFog = (fogParams.z > 0.5) ? clamp((inPos.z * fogParams.x + fogParams.y) / 255.0, 0.0, 1.0) : 0.0;
})";

        static const char* kFS = R"(#version 330 core
layout(std140) uniform Cb {
    vec4 primColor; vec4 envColor; vec4 blendParams;
    ivec4 rgbMux0; ivec4 alphaMux0; ivec4 rgbMux1; ivec4 alphaMux1;
    ivec4 tileMeta[3]; ivec4 tileWrap[3]; ivec4 tileDim[3]; ivec4 flags;
    vec4 solidColor; vec4 solidColor2; vec4 fogColor; vec4 fogParams;
};
uniform sampler2D tex0; uniform sampler2D tex1; uniform sampler2D tex2;
in float vOow; in vec4 vCol; in vec2 vUv; in float vFog;
out vec4 fragColor;

int wrapCoord(int c, int mask, int mode, int limit) {
    if ((mode & 2) != 0) { if (limit > 0 && c > limit) c = limit; if (c < 0) c = 0; }
    if (mask != 0) { int m = 1 << mask; if ((mode & 1) != 0 && (c & m) != 0) c = ~c; c = c & (m - 1); }
    else if (c < 0) c = 0;
    return c;
}
vec4 loadTile(int which, int x, int y) {
    if (which == 1) return texelFetch(tex1, ivec2(x, y), 0);
    if (which == 2) return texelFetch(tex2, ivec2(x, y), 0);
    return texelFetch(tex0, ivec2(x, y), 0);
}
vec4 fetchWrapped(int which, int si, int ti, ivec4 meta, ivec4 wr, ivec4 dm) {
    return loadTile(which, clamp(wrapCoord(si, meta.z, wr.x, wr.z), 0, dm.x - 1),
                           clamp(wrapCoord(ti, meta.w, wr.y, wr.w), 0, dm.y - 1));
}
vec4 sampleTile(int which, vec2 uv) {
    ivec4 meta = (which == 1) ? tileMeta[1] : ((which == 2) ? tileMeta[2] : tileMeta[0]);
    ivec4 wr = (which == 1) ? tileWrap[1] : ((which == 2) ? tileWrap[2] : tileWrap[0]);
    ivec4 dm = (which == 1) ? tileDim[1] : ((which == 2) ? tileDim[2] : tileDim[0]);
    float sr = uv.x - float(meta.x) * 0.25, tr = uv.y - float(meta.y) * 0.25;
    if (flags.y == 0) {
        return loadTile(which, clamp(wrapCoord(int(floor(sr)), meta.z, wr.x, wr.z), 0, dm.x - 1),
                               clamp(wrapCoord(int(floor(tr)), meta.w, wr.y, wr.w), 0, dm.y - 1));
    }
    float us = sr - 0.5, ut = tr - 0.5;
    float fs0 = floor(us), ft0 = floor(ut);
    int s0 = int(fs0), t0 = int(ft0);
    float fs = us - fs0, ft = ut - ft0;
    vec4 c00 = fetchWrapped(which, s0, t0, meta, wr, dm);
    vec4 c10 = fetchWrapped(which, s0 + 1, t0, meta, wr, dm);
    vec4 c01 = fetchWrapped(which, s0, t0 + 1, meta, wr, dm);
    if (fs + ft <= 1.0) return c00 * (1.0 - fs - ft) + c10 * fs + c01 * ft;
    vec4 c11 = fetchWrapped(which, s0 + 1, t0 + 1, meta, wr, dm);
    return c11 * (fs + ft - 1.0) + c10 * (1.0 - ft) + c01 * (1.0 - fs);
}
vec3 pickRGB(int code, vec4 comb, vec4 t0, vec4 t1, vec4 shade) {
    if (code == 0) return comb.rgb; if (code == 1) return t0.rgb; if (code == 2) return t1.rgb;
    if (code == 3) return primColor.rgb; if (code == 4) return shade.rgb; if (code == 5) return envColor.rgb;
    return vec3(0.0);
}
float pickA(int code, vec4 comb, vec4 t0, vec4 t1, vec4 shade) {
    if (code == 0) return comb.a; if (code == 1) return t0.a; if (code == 2) return t1.a;
    if (code == 3) return primColor.a; if (code == 4) return shade.a; if (code == 5) return envColor.a;
    if (code == 6) return 1.0; return 0.0;
}
vec4 combineCycle(ivec4 rg, ivec4 al, vec4 comb, vec4 t0, vec4 t1, vec4 shade) {
    vec3 A3 = (rg.x == 6) ? vec3(1.0) : ((rg.x == 7) ? vec3(0.5) : pickRGB(rg.x, comb, t0, t1, shade));
    vec3 B3 = pickRGB(rg.y, comb, t0, t1, shade);
    vec3 C3 = vec3(0.0); int cc = rg.z;
    if (cc < 6) C3 = pickRGB(cc, comb, t0, t1, shade);
    else if (cc == 7) C3 = comb.aaa; else if (cc == 8) C3 = t0.aaa; else if (cc == 9) C3 = t1.aaa;
    else if (cc == 10) C3 = primColor.aaa; else if (cc == 11) C3 = shade.aaa; else if (cc == 12) C3 = envColor.aaa;
    else if (cc == 14) C3 = vec3(blendParams.x);
    vec3 D3 = (rg.w == 6) ? vec3(1.0) : pickRGB(rg.w, comb, t0, t1, shade);
    float Aa = pickA(al.x, comb, t0, t1, shade), Ba = pickA(al.y, comb, t0, t1, shade), Da = pickA(al.w, comb, t0, t1, shade);
    float Ca = 0.0; int ac = al.z;
    if (ac == 1) Ca = t0.a; else if (ac == 2) Ca = t1.a; else if (ac == 3) Ca = primColor.a;
    else if (ac == 4) Ca = shade.a; else if (ac == 5) Ca = envColor.a; else if (ac == 6) Ca = blendParams.x;
    return vec4(clamp((A3 - B3) * C3 + D3, 0.0, 1.0), clamp((Aa - Ba) * Ca + Da, 0.0, 1.0));
}
vec4 runCombiner(vec2 uv, vec4 shade) {
    vec4 t0 = sampleTile(0, uv), zero = vec4(0.0);
    if (flags.z == 0) return combineCycle(rgbMux0, alphaMux0, zero, t0, t0, shade);
    vec4 t1 = (flags.w != 0) ? sampleTile(1, uv) : t0;
    vec4 comb = combineCycle(rgbMux0, alphaMux0, zero, t0, t1, shade);
    vec4 t2 = (flags.w != 0) ? sampleTile(2, uv) : t1;
    return combineCycle(rgbMux1, alphaMux1, comb, t1, t2, shade);
}
float q5(float c) { int v = int(clamp(c, 0.0, 1.0) * 31.0 + 0.5); return float((v << 3) | (v >> 2)) / 255.0; }
void main() {
    int mode = flags.x;
    if (mode == 2) { fragColor = vec4(q5(solidColor.r), q5(solidColor.g), q5(solidColor.b), solidColor.a); return; }
    if (mode == 3) {
        int px = int(floor(gl_FragCoord.x)), sc = max(1, int(blendParams.z + 0.5));
        vec4 c = ((px / sc) & 1) != 0 ? solidColor2 : solidColor;
        fragColor = vec4(q5(c.r), q5(c.g), q5(c.b), 1.0); return;
    }
    vec2 uv = (abs(vOow) > 1e-12) ? (vUv / vOow) : vec2(0.0);
    vec4 res = (mode == 1) ? sampleTile(0, uv) : runCombiner(uv, vCol);
    if (fogParams.z > 0.5 && fogParams.w > 0.5) res.rgb = mix(res.rgb, fogColor.rgb, vFog);
    if (res.a < blendParams.y) discard;
    fragColor = res;
})";

        GLuint vs = compileShader(GL_VERTEX_SHADER, kVS), fs = compileShader(GL_FRAGMENT_SHADER, kFS);
        if (!vs || !fs) return false;
        prog_ = glCreateProgram();
        glAttachShader(prog_, vs); glAttachShader(prog_, fs); glLinkProgram(prog_);
        glDeleteShader(vs); glDeleteShader(fs);
        GLint linked = 0; glGetProgramiv(prog_, GL_LINK_STATUS, &linked);
        if (!linked) return false;

        glUseProgram(prog_);
        glUniformBlockBinding(prog_, glGetUniformBlockIndex(prog_, "Cb"), 0);
        glUniform1i(glGetUniformLocation(prog_, "tex0"), 0);
        glUniform1i(glGetUniformLocation(prog_, "tex1"), 1);
        glUniform1i(glGetUniformLocation(prog_, "tex2"), 2);

        glGenVertexArrays(1, &vao_); glGenBuffers(1, &vbo_); glGenBuffers(1, &ubo_);
        glBindVertexArray(vao_); glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        glEnableVertexAttribArray(0); glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), reinterpret_cast<void*>(offsetof(GpuVertex, x)));
        glEnableVertexAttribArray(1); glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), reinterpret_cast<void*>(offsetof(GpuVertex, oow)));
        glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), reinterpret_cast<void*>(offsetof(GpuVertex, r)));
        glEnableVertexAttribArray(3); glVertexAttribPointer(3, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVertex), reinterpret_cast<void*>(offsetof(GpuVertex, so)));
        glBindVertexArray(0);

        glBindBuffer(GL_UNIFORM_BUFFER, ubo_);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(GpuConstants), nullptr, GL_DYNAMIC_DRAW);

        uint32_t white = 0xFFFFFFFFu;
        glGenTextures(1, &fallback_tex_); glBindTexture(GL_TEXTURE_2D, fallback_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        ready_ = create_targets(320 * scale_, 240 * scale_);
        return ready_;
    }

    static void tileDims(const TileDesc& td, int& tw, int& th) {
        tw = (td.sh > td.sl) ? (((td.sh - td.sl) >> 2) + 1) : 1;
        th = (td.th > td.tl) ? (((td.th - td.tl) >> 2) + 1) : 1;
        if (td.masks > 0) tw = std::max(tw, 1 << td.masks);
        if (td.maskt > 0) th = std::max(th, 1 << td.maskt);
        tw = std::clamp(tw, 1, 1024);
        th = std::clamp(th, 1, 1024);
    }
    static void copyColor(float dst[4], const Color& c) {
        dst[0] = c.r; dst[1] = c.g; dst[2] = c.b; dst[3] = c.a;
    }

    uint64_t hashTmem(const TileKey& k) const {
        uint64_t h = 14695981039346656037ull;
        const uint8_t* p = owner_->tmem_;
        for (size_t i = 0; i < 4096u; i += 8u) { uint64_t w = 0; std::memcpy(&w, p + i, 8); h ^= w; h *= 1099511628211ull; }
        if (k.fmt == 2) {
            for (size_t i = 2048u; i < 4096u; i += 8u) { uint64_t w = 0; std::memcpy(&w, p + i, 8); h ^= w; h *= 1099511628211ull; }
        }
        return h;
    }

    std::shared_ptr<TileTexture> resolveTile(int tileIdx) {
        const int idx = tileIdx & 7;
        const TileDesc& td = owner_->tiles_[idx];
        TileKey key{};
        key.fmt = uint32_t(td.fmt); key.siz = uint32_t(td.siz); key.pal = uint32_t(td.pal);
        key.cms = uint32_t(td.cms); key.cmt = uint32_t(td.cmt);
        key.masks = uint32_t(td.masks); key.maskt = uint32_t(td.maskt);
        key.line = uint32_t(td.line); key.tmem = uint32_t(td.tmem);
        key.sl = uint32_t(td.sl); key.tl = uint32_t(td.tl);
        key.sh = uint32_t(td.sh); key.th = uint32_t(td.th);
        key.ia = 0u; key.tlut = (owner_->other_h_ >> 14) & 3u;

        auto& res = resolved_[idx];
        if (res.version == owner_->tmem_version_ && res.key.metaEqual(key) && res.tex) {
            res.tex->last_used = frame_index_;
            return res.tex;
        }
        key.content_hash = hashTmem(key);
        auto it = cache_.find(key);
        if (it != cache_.end()) {
            it->second->last_used = frame_index_;
            res.version = owner_->tmem_version_; res.key = key; res.tex = it->second;
            return res.tex;
        }

        int tw = 1, th = 1;
        tileDims(td, tw, th);
        std::vector<uint8_t> rgba(size_t(tw) * size_t(th) * 4u);
        for (int y = 0; y < th; ++y) {
            for (int x = 0; x < tw; ++x) {
                const Color c = owner_->fetch_texel(td, x, y);
                uint8_t* p = rgba.data() + (size_t(y) * size_t(tw) + size_t(x)) * 4u;
                p[0] = uint8_t(std::clamp(c.r, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[1] = uint8_t(std::clamp(c.g, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[2] = uint8_t(std::clamp(c.b, 0.0f, 1.0f) * 255.0f + 0.5f);
                p[3] = uint8_t(std::clamp(c.a, 0.0f, 1.0f) * 255.0f + 0.5f);
            }
        }
        auto tex = std::make_shared<TileTexture>();
        tex->w = tw; tex->h = th; tex->last_used = frame_index_;
        tex->fmt = td.fmt; tex->siz = td.siz; tex->pal = td.pal;
        glGenTextures(1, &tex->tex);
        glBindTexture(GL_TEXTURE_2D, tex->tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, tw, th, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

        cache_[key] = tex;
        while (cache_.size() > 128u) {
            auto victim = cache_.begin();
            for (auto ci = cache_.begin(); ci != cache_.end(); ++ci) {
                if (ci->second->last_used < victim->second->last_used) victim = ci;
            }
            cache_.erase(victim);
        }
        res.version = owner_->tmem_version_; res.key = key; res.tex = tex;
        return tex;
    }

    void fillTileConstants(GpuConstants& c, int tileIdx, int slot) {
        const TileDesc& td = owner_->tiles_[tileIdx & 7];
        const int slim = td.sh > td.sl ? ((td.sh - td.sl) >> 2) : 0;
        const int tlim = td.th > td.tl ? ((td.th - td.tl) >> 2) : 0;
        int tw = 1, th = 1;
        tileDims(td, tw, th);
        c.tileMeta[slot][0] = td.sl; c.tileMeta[slot][1] = td.tl;
        c.tileMeta[slot][2] = td.masks; c.tileMeta[slot][3] = td.maskt;
        c.tileWrap[slot][0] = td.cms; c.tileWrap[slot][1] = td.cmt;
        c.tileWrap[slot][2] = slim; c.tileWrap[slot][3] = tlim;
        c.tileDim[slot][0] = tw; c.tileDim[slot][1] = th;
    }

    void fillBaseConstants(GpuConstants& c) {
        float r, g, b, a;
        rgba8_to_color(owner_->prim_color_, r, g, b, a);
        c.primColor[0] = r; c.primColor[1] = g; c.primColor[2] = b; c.primColor[3] = a;
        rgba8_to_color(owner_->env_color_, r, g, b, a);
        c.envColor[0] = r; c.envColor[1] = g; c.envColor[2] = b; c.envColor[3] = a;
        c.blendParams[0] = owner_->prim_lodfrac_; c.blendParams[2] = float(scale_);
        rgba8_to_color(owner_->fog_color_, r, g, b, a);
        c.fogColor[0] = r; c.fogColor[1] = g; c.fogColor[2] = b; c.fogColor[3] = a;
        c.fogParams[0] = float(owner_->fog_mul_); c.fogParams[1] = float(owner_->fog_off_);
        c.fogParams[2] = (owner_->geom_ & G_FOG) ? 1.0f : 0.0f;
        c.fogParams[3] = owner_->fog_blend_selected() ? 1.0f : 0.0f;
        for (int i = 0; i < 4; ++i) {
            c.rgbMux0[i] = owner_->mux_.rgb[0][i]; c.alphaMux0[i] = owner_->mux_.alpha[0][i];
            c.rgbMux1[i] = owner_->mux_.rgb[1][i]; c.alphaMux1[i] = owner_->mux_.alpha[1][i];
        }
    }

    GpuState makeTriangleState(bool bilerp_state) {
        GpuState st{}; fillBaseConstants(st.consts);
        const bool two = owner_->cycle_type() == 1, mux_t1 = two && owner_->mux_t1_;
        const int tile = owner_->tex_tile_ & 7;
        st.tiles[0] = resolveTile(tile);
        st.tiles[1] = mux_t1 ? resolveTile((tile + 1) & 7) : st.tiles[0];
        st.tiles[2] = mux_t1 ? resolveTile((tile + 2) & 7) : st.tiles[0];
        fillTileConstants(st.consts, tile, 0);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 1) & 7) : tile, 1);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 2) & 7) : tile, 2);
        st.consts.flags[0] = 0; st.consts.flags[1] = owner_->use_bilerp(bilerp_state) ? 1 : 0;
        st.consts.flags[2] = two ? 1 : 0; st.consts.flags[3] = mux_t1 ? 1 : 0;
        const uint32_t ol = owner_->other_l_;
        float cut = ((ol & 3u) != 0) ? std::max(0.25f, float(owner_->blend_color_ & 0xFFu) / 255.0f) : ((ol & 0x3000u) ? 0.5f : 0.0f);
        const bool force_bl = (ol & 0x4000u) != 0;
        if (force_bl) cut = std::max(cut, 0.004f);
        st.consts.blendParams[1] = cut; st.blend = force_bl;
        const bool ztest = (owner_->geom_ & G_ZBUFFER) && (ol & 0x10u);
        const bool zupd = (owner_->geom_ & G_ZBUFFER) && (ol & 0x20u);
        st.depthMode = uint8_t((ztest ? 1 : 0) | (zupd ? 2 : 0));
        st.scissor[0] = std::clamp(owner_->sc_x0_, 0, w_); st.scissor[1] = std::clamp(owner_->sc_y0_, 0, h_);
        st.scissor[2] = std::clamp(owner_->sc_x1_, 0, w_); st.scissor[3] = std::clamp(owner_->sc_y1_, 0, h_);
        return st;
    }

    GpuState makeTexRectState(int tile, bool copy, bool bilerp_state) {
        GpuState st{}; fillBaseConstants(st.consts);
        const bool two = owner_->cycle_type() == 1, mux_t1 = !copy && two && owner_->mux_t1_;
        tile &= 7;
        st.tiles[0] = resolveTile(tile);
        st.tiles[1] = mux_t1 ? resolveTile((tile + 1) & 7) : st.tiles[0];
        st.tiles[2] = mux_t1 ? resolveTile((tile + 2) & 7) : st.tiles[0];
        fillTileConstants(st.consts, tile, 0);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 1) & 7) : tile, 1);
        fillTileConstants(st.consts, mux_t1 ? ((tile + 2) & 7) : tile, 2);
        st.consts.flags[0] = copy ? 1 : 0; st.consts.flags[1] = owner_->use_bilerp(bilerp_state) ? 1 : 0;
        st.consts.flags[2] = two ? 1 : 0; st.consts.flags[3] = mux_t1 ? 1 : 0;
        const uint32_t ol = owner_->other_l_, force_bl = (ol & 0x4000u) != 0;
        st.consts.blendParams[1] = copy ? 0.5f : (((ol & 3u) != 0 || (ol & 0x3000u) != 0) ? 0.5f : (force_bl ? 0.004f : 0.0f));
        st.blend = force_bl; st.scissor[2] = w_; st.scissor[3] = h_;
        return st;
    }

    GpuState makeFillState(bool checker) {
        GpuState st{};
        if (checker) {
            float r, g, b;
            unpack5551(uint16_t(owner_->fill_color_ >> 16), r, g, b);
            st.consts.solidColor[0] = r; st.consts.solidColor[1] = g; st.consts.solidColor[2] = b; st.consts.solidColor[3] = 1.0f;
            unpack5551(uint16_t(owner_->fill_color_), r, g, b);
            st.consts.solidColor2[0] = r; st.consts.solidColor2[1] = g; st.consts.solidColor2[2] = b; st.consts.solidColor2[3] = 1.0f;
            st.consts.flags[0] = 3;
        } else {
            Color out = owner_->run_combiner(Color{0.f, 0.f, 0.f, 1.f}, 0.f, 0.f, 0, false);
            st.blend = (owner_->other_l_ & 0x4000u) != 0;
            if (st.blend) out.a = owner_->rdp_blend_alpha(out.a);
            copyColor(st.consts.solidColor, out); copyColor(st.consts.solidColor2, out);
            st.consts.flags[0] = 2;
        }
        st.consts.blendParams[2] = float(scale_); st.scissor[2] = w_; st.scissor[3] = h_;
        return st;
    }

    static bool sameState(const GpuState& a, const GpuState& b) {
        return a.depthMode == b.depthMode && a.blend == b.blend &&
               std::memcmp(a.scissor, b.scissor, sizeof(a.scissor)) == 0 &&
               std::memcmp(&a.consts, &b.consts, sizeof(GpuConstants)) == 0 &&
               a.tiles[0] == b.tiles[0] && a.tiles[1] == b.tiles[1] && a.tiles[2] == b.tiles[2];
    }

    GpuVertex makeVertex(const SVtx& v) const {
        return {(v.x / float(w_)) * 2.0f - 1.0f, 1.0f - (v.y / float(h_)) * 2.0f, v.z, v.oow, v.r, v.g, v.b, v.a, v.so, v.to};
    }
    GpuVertex quadVertex(float sx, float sy, float s, float t) const {
        return {(sx / float(w_)) * 2.0f - 1.0f, 1.0f - (sy / float(h_)) * 2.0f, 0.0f, 1.0f, 1.f, 1.f, 1.f, 1.f, s, t};
    }
    void addBatch(const GpuState& st) {
        if (batches_.empty() || !sameState(batches_.back().state, st)) batches_.push_back({uint32_t(vertices_.size()), 0, st});
    }
    void appendTriangle(const SVtx& a, const SVtx& b, const SVtx& c) {
        addBatch(makeTriangleState(((owner_->other_h_ >> 12) & 3u) != 0));
        vertices_.push_back(makeVertex(a)); vertices_.push_back(makeVertex(b)); vertices_.push_back(makeVertex(c));
        batches_.back().count += 3;
    }
    void appendQuad(const GpuState& st, const GpuVertex& a, const GpuVertex& b, const GpuVertex& c, const GpuVertex& d) {
        addBatch(st);
        vertices_.push_back(a); vertices_.push_back(b); vertices_.push_back(c);
        vertices_.push_back(a); vertices_.push_back(c); vertices_.push_back(d);
        batches_.back().count += 6;
    }

    void appendTexRect(int x0, int y0, int xs, int ys, int xe, int ye, bool flip, bool copy,
                       int32_t base_s_fx, int32_t base_t_fx, int32_t step_s_fx, int32_t step_t_fx,
                       int tile, bool bilerp_state) {
        const GpuState st = makeTexRectState(tile, copy, bilerp_state);
        const float bs = float(base_s_fx) / 65536.0f, bt = float(base_t_fx) / 65536.0f;
        const float ss = float(step_s_fx) / 65536.0f, stp = float(step_t_fx) / 65536.0f;
        auto uvAt = [&](float sx, float sy) -> std::array<float, 2> {
            const float dx = sx - float(x0) - 0.5f, dy = sy - float(y0) - 0.5f;
            return flip ? std::array<float, 2>{bs + dy * stp, bt + dx * ss} : std::array<float, 2>{bs + dx * ss, bt + dy * stp};
        };
        const auto u00 = uvAt(float(xs), float(ys)), u10 = uvAt(float(xe), float(ys));
        const auto u11 = uvAt(float(xe), float(ye)), u01 = uvAt(float(xs), float(ye));
        appendQuad(st, quadVertex(float(xs), float(ys), u00[0], u00[1]), quadVertex(float(xe), float(ys), u10[0], u10[1]),
                       quadVertex(float(xe), float(ye), u11[0], u11[1]), quadVertex(float(xs), float(ye), u01[0], u01[1]));
    }
    void appendFill(int xs, int ys, int xe, int ye, bool checker) {
        appendQuad(makeFillState(checker), quadVertex(float(xs), float(ys), 0.f, 0.f), quadVertex(float(xe), float(ys), 0.f, 0.f),
                                           quadVertex(float(xe), float(ye), 0.f, 0.f), quadVertex(float(xs), float(ye), 0.f, 0.f));
    }
    void appendSolidColor(int xs, int ys, int xe, int ye, const Color& c) {
        GpuState st{}; copyColor(st.consts.solidColor, c); copyColor(st.consts.solidColor2, c);
        st.consts.flags[0] = 2; st.consts.blendParams[2] = float(scale_); st.scissor[2] = w_; st.scissor[3] = h_;
        appendQuad(st, quadVertex(float(xs), float(ys), 0.f, 0.f), quadVertex(float(xe), float(ys), 0.f, 0.f),
                       quadVertex(float(xe), float(ye), 0.f, 0.f), quadVertex(float(xs), float(ye), 0.f, 0.f));
    }
    bool clearFullTarget(const F3dex2Renderer::Color& c) {
        if (!batches_.empty() || !vertices_.empty()) return false;
        pending_clear_ = true;
        pending_clear_color_[0] = c.r; pending_clear_color_[1] = c.g; pending_clear_color_[2] = c.b; pending_clear_color_[3] = c.a;
        return true;
    }
    void beginFrame() {
        ++frame_index_; vertices_.clear(); batches_.clear(); pending_clear_ = false;
        if (vertices_.capacity() < 8192u) vertices_.reserve(8192u);
    }
    void finishFrame() {
        const bool has_geom = !batches_.empty() && !vertices_.empty();
        if (!has_geom && !pending_clear_) { vertices_.clear(); batches_.clear(); return; }
        if (!fbo_ && !create_targets(320 * scale_, 240 * scale_)) { vertices_.clear(); batches_.clear(); pending_clear_ = false; return; }

        glBindFramebuffer(GL_FRAMEBUFFER, fbo_);
        glViewport(0, 0, w_, h_);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        if (pending_clear_) {
            glClearColor(pending_clear_color_[0], pending_clear_color_[1], pending_clear_color_[2], pending_clear_color_[3]);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            pending_clear_ = false;
        } else {
            glClear(GL_DEPTH_BUFFER_BIT);
        }
        if (!has_geom) { glBindFramebuffer(GL_FRAMEBUFFER, 0); vertices_.clear(); batches_.clear(); return; }

        glUseProgram(prog_); glBindVertexArray(vao_); glBindBuffer(GL_ARRAY_BUFFER, vbo_);
        if (vertices_.size() > vbo_cap_) {
            vbo_cap_ = vertices_.size() * 2u;
            glBufferData(GL_ARRAY_BUFFER, vbo_cap_ * sizeof(GpuVertex), nullptr, GL_DYNAMIC_DRAW);
        }
        glBufferSubData(GL_ARRAY_BUFFER, 0, vertices_.size() * sizeof(GpuVertex), vertices_.data());
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo_);
        glDisable(GL_CULL_FACE); glEnable(GL_SCISSOR_TEST);

        for (const auto& batch : batches_) {
            if (batch.count == 0) continue;
            glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(GpuConstants), &batch.state.consts);
            if (batch.state.depthMode & 1) { glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LEQUAL); } else glDisable(GL_DEPTH_TEST);
            glDepthMask((batch.state.depthMode & 2) ? GL_TRUE : GL_FALSE);
            if (batch.state.blend) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); } else glDisable(GL_BLEND);
            glScissor(batch.state.scissor[0], batch.state.scissor[1],
                      std::max(0, batch.state.scissor[2] - batch.state.scissor[0]),
                      std::max(0, batch.state.scissor[3] - batch.state.scissor[1]));
            for (int i = 0; i < 3; ++i) {
                glActiveTexture(GL_TEXTURE0 + i);
                glBindTexture(GL_TEXTURE_2D, (batch.state.tiles[i] && batch.state.tiles[i]->tex) ? batch.state.tiles[i]->tex : fallback_tex_);
            }
            glDrawArrays(GL_TRIANGLES, batch.first, batch.count);
        }
        glDisable(GL_SCISSOR_TEST); glDepthMask(GL_TRUE); glBindVertexArray(0); glUseProgram(0); glBindFramebuffer(GL_FRAMEBUFFER, 0);
        vertices_.clear(); batches_.clear();
    }
    void resize(int scale) {
        scale = std::clamp(scale, 1, 3);
        const int nw = 320 * scale, nh = 240 * scale;
        scale_ = scale; vertices_.clear(); batches_.clear(); pending_clear_ = false; resolved_ = {};
        if (!ready_) { w_ = nw; h_ = nh; return; }
        if (nw == w_ && nh == h_ && color_tex_) return;
        create_targets(nw, nh);
    }
    bool present(Win32Display& display) {
        if (!ready_ || !color_tex_) return false;
        return display.present_d3d11_texture(reinterpret_cast<void*>(uintptr_t(color_tex_)), w_, h_);
    }
};

#endif

// ---------------------------------------------------------------------------------------------
// Frame entry points
// ---------------------------------------------------------------------------------------------
F3dex2Renderer::F3dex2Renderer() {
    set_resolution_scale(1);
}
F3dex2Renderer::~F3dex2Renderer() = default;

bool F3dex2Renderer::initialize_gpu(void* d3d_device, void* d3d_context) {
    gpu_.reset();
#ifdef _WIN32
    if (!d3d_device || !d3d_context) {
        global_runtime().log_trace("[GPU] init failed: no D3D11 device/context");
        return false;
    }
#endif
#ifdef _WIN32
    auto gpu = std::make_unique<GpuRenderer>(this, static_cast<ID3D11Device*>(d3d_device), static_cast<ID3D11DeviceContext*>(d3d_context));
#else
    (void)d3d_device; (void)d3d_context;
    auto gpu = std::make_unique<GpuRenderer>(this); gpu->resize(res_scale_);
#endif
    if (!gpu->init()) {
        global_runtime().log_trace(std::format("[GPU] init failed: {}", gpu->last_error_.empty() ? "device/resource setup" : gpu->last_error_));
        return false;
    }
    gpu_ = std::move(gpu);
    return true;
}

bool F3dex2Renderer::gpu_active() const noexcept {
    return gpu_ && gpu_->ready();
}

bool F3dex2Renderer::present_gpu(Win32Display& display) {
    return gpu_ && gpu_->present(display);
}



void F3dex2Renderer::set_resolution_scale(int scale) {
    scale = std::clamp(scale, 1, 3);
    const size_t pixels = size_t(320 * scale) * size_t(240 * scale);
    if (res_scale_ == scale && (gpu_ || z_internal_.size() == pixels)) return;
    res_scale_ = scale;
    hi_fb_by_cimg_.clear();
    hi_fb_cur_ = nullptr;
    if (gpu_) gpu_->resize(scale);
    if (gpu_active()) z_internal_.clear();
    else z_internal_.assign(pixels, uint16_t(ZFAR_FILL));
}

const std::vector<uint32_t>* F3dex2Renderer::hi_fb_for(uint32_t cimg) const noexcept {
    if (gpu_active()) return nullptr;
    const auto it = hi_fb_by_cimg_.find(cimg & 0x1FFFFFFFu);
    return it == hi_fb_by_cimg_.end() ? nullptr : &it->second;
}

const std::vector<uint32_t>& F3dex2Renderer::hi_fb() const noexcept {
    static const std::vector<uint32_t> empty;
    return hi_fb_cur_ ? *hi_fb_cur_ : empty;
}

void F3dex2Renderer::preallocate_framebuffer(uint32_t cimg) {
    if (gpu_active()) return;
    cimg &= 0x1FFFFFFFu;
    const size_t pixels = size_t(320 * res_scale_) * size_t(240 * res_scale_);
    if (z_internal_.size() != pixels) z_internal_.assign(pixels, uint16_t(ZFAR_FILL));
    auto& fb = hi_fb_by_cimg_[cimg];
    if (fb.size() != pixels) fb.assign(pixels, 0xFF000000u);
}

void F3dex2Renderer::select_hi_fb(uint32_t cimg) {
    if (gpu_active()) { hi_fb_cur_ = nullptr; return; }
    cimg &= 0x1FFFFFFFu;
    preallocate_framebuffer(cimg);
    hi_fb_cur_ = &hi_fb_by_cimg_[cimg];
}

void F3dex2Renderer::sync_hi_fb_to_rdram() {
    if (res_scale_ <= 1 || !rdram_ || !hi_fb_cur_ || cimg_siz_ != 2) return;
    const int scale = res_scale_;
    const int hiw = 320 * scale, hih = 240 * scale;
    const int nw = std::min(320, static_cast<int>(cimg_w_));
    const bool do_color = cimg_ != 0 && size_t(cimg_) + size_t(cimg_w_) * 240u * 2u <= rdram_size_;
    const bool do_z = zimg_ != 0 && size_t(zimg_) + 320u * 240u * 2u <= rdram_size_;
    if ((!do_color && !do_z) || nw <= 0) return;
    for (int ny = 0; ny < 240; ++ny) {
        const int hy = std::min(ny * scale + scale / 2, hih - 1);
        const size_t hi_row = size_t(hy) * size_t(hiw);
        for (int nx = 0; nx < nw; ++nx) {
            const int hx = std::min(nx * scale + scale / 2, hiw - 1);
            if (do_color) {
                const uint32_t px = (*hi_fb_cur_)[hi_row + size_t(hx)];
                const uint16_t c = uint16_t((uint32_t(channel8_to_5((px >> 16) & 0xFF)) << 11) |
                                            (uint32_t(channel8_to_5((px >> 8) & 0xFF)) << 6) |
                                            (uint32_t(channel8_to_5(px & 0xFF)) << 1) | 1u);
                const uint32_t off = cimg_ + (uint32_t(ny) * cimg_w_ + uint32_t(nx)) * 2u;
                if (off + 2 <= rdram_size_) { rdram_[off] = uint8_t(c >> 8); rdram_[off + 1] = uint8_t(c); }
            }
            if (do_z) {
                const uint16_t z = z_internal_[hi_row + size_t(hx)];
                const uint32_t zoff = zimg_ + (uint32_t(ny) * 320u + uint32_t(nx)) * 2u;
                if (zoff + 2 <= rdram_size_) { rdram_[zoff] = uint8_t(z >> 8); rdram_[zoff + 1] = uint8_t(z); }
            }
        }
    }
}

uint32_t F3dex2Renderer::resolve_addr(uint32_t seg_addr) const {
    if (seg_addr >= 0x80000000u && seg_addr < 0x80800000u) return seg_addr & 0x1FFFFFFFu;
    return (seg_base_[(seg_addr >> 24) & 0x0Fu] + (seg_addr & 0x00FFFFFFu)) & 0x1FFFFFFFu;
}

void F3dex2Renderer::begin_frame(uint8_t* rdram, size_t rdram_size, uint32_t& active_fb_phys) {
    fog_active_last_frame_ = fog_active_this_frame_;
    fog_active_this_frame_ = false;
    rdram_ = rdram; rdram_size_ = rdram_size; active_fb_ = &active_fb_phys;
    cimg_ = active_fb_phys & 0x1FFFFFFFu; cimg_w_ = 320; cimg_siz_ = 2;
    geom_ = 0; other_l_ = 0; other_h_ = 0;
    const int scale = res_scale_;
    const int hiw = 320 * scale, hih = 240 * scale;
    const size_t hi_pixels = size_t(hiw) * size_t(hih);
    if (gpu_active()) {
        hi_fb_cur_ = nullptr;
        gpu_->beginFrame();
    } else {
        select_hi_fb(cimg_);
    }
    sc_x0_ = 0; sc_y0_ = 0; sc_x1_ = hiw; sc_y1_ = hih;
    for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) mv_.m[i][j] = proj_.m[i][j] = (i == j) ? 1.0f : 0.0f;
    mv_sp_ = 0;
    tex_on_ = true; tex_tile_ = 0; tex_sc_s_ = tex_sc_t_ = 1.0f;
    vp_sx_ = 160.0f * float(scale); vp_sy_ = 120.0f * float(scale);
    vp_tx_ = 160.0f * float(scale); vp_ty_ = 120.0f * float(scale);
    num_lights_ = 0;
    // Default combiner: TEXEL0 * SHADE (rgb and alpha), both cycles.
    for (int c = 0; c < 2; ++c) {
        mux_.rgb[c][0] = 1; mux_.rgb[c][1] = 8; mux_.rgb[c][2] = 4; mux_.rgb[c][3] = 7;
        mux_.alpha[c][0] = 1; mux_.alpha[c][1] = 7; mux_.alpha[c][2] = 4; mux_.alpha[c][3] = 7;
    }
    mux_t1_ = false;
    if (!gpu_active()) {
        if (z_internal_.size() != hi_pixels) z_internal_.assign(hi_pixels, uint16_t(ZFAR_FILL));
        else std::fill(z_internal_.begin(), z_internal_.end(), uint16_t(ZFAR_FILL));
    }
    stat_tris_ = stat_rects_ = stat_cmds_ = 0;
    d_vtx_cmds_ = d_tri_cmds_ = d_dl_calls_ = d_tris_in_ = d_mtx_cmds_ = 0;
    d_rej_clip_ = d_rej_cull_ = d_rej_z_ = d_rej_off_ = d_drawn_ = 0;
    d_samples_.clear(); d_mtx_log_.clear(); d_first_vtx_w0_ = 0;
}

void F3dex2Renderer::execute_frame(uint8_t* rdram, size_t rdram_size, uint32_t& active_fb_phys) {
    if (!rdram || rdram_size < 0x200000) return;
    uint32_t dl_start = 0;
    for (uint32_t off = 0x00110000u; off + 24 <= 0x00780000u && off + 24 <= rdram_size; off += 8) {
        const uint32_t w0 = be32(rdram + off), w1 = be32(rdram + off + 4);
        const uint8_t next_op = rdram[off + 8];
        if (w0 == 0xE7000000u && w1 == 0 && (next_op == 0xFFu || next_op == 0xBAu || next_op == 0xB9u || next_op == 0x06u)) {
            dl_start = 0x80000000u | off;
            break;
        }
    }
    if (dl_start) submit_dl(rdram, rdram_size, dl_start, active_fb_phys);
}

void F3dex2Renderer::submit_dl(uint8_t* rdram, size_t rdram_size, uint32_t dl_vaddr, uint32_t& active_fb_phys) {
    if (!rdram || rdram_size < 0x200000) return;
    begin_frame(rdram, rdram_size, active_fb_phys);
    // Auto-detect F3DEX2 vs F3DEX1 from the root display list opcodes
    f3dex2_ = false;
    const uint32_t root_pc = resolve_addr(dl_vaddr);
    for (uint32_t i = 0; i < 64 && root_pc != 0 && size_t(root_pc) + i * 8 + 8 <= rdram_size_; ++i) {
        const uint8_t op = rdram_[root_pc + i * 8];
        if (op == 0xDE || op == 0xDF || op == 0xDA || op == 0xDB || op == 0xDC || op == 0xD9 || op == 0xD8 || op == 0xD7 || op == 0xE2 || op == 0xE3) {
            f3dex2_ = true;
            break;
        }
        if (op == 0xB8 || op == 0xBF || op == 0xB1 || op == 0xBC || op == 0xBD) {
            f3dex2_ = false;
            break;
        }
    }
    run_dl(dl_vaddr, 0);
    if (gpu_active()) gpu_->finishFrame();
    else if (res_scale_ > 1) sync_hi_fb_to_rdram();
    ++frame_no_;
}

// ---------------------------------------------------------------------------------------------
// Pixel access
// ---------------------------------------------------------------------------------------------
void F3dex2Renderer::write_rdram_mirror(int hx, int hy, uint16_t c) {
    if (cimg_siz_ != 2 || cimg_ == 0) return;
    const int nx = hx / res_scale_, ny = hy / res_scale_;
    if (nx < 0 || ny < 0) return;
    const uint32_t off = cimg_ + (uint32_t(ny) * cimg_w_ + uint32_t(nx)) * 2u;
    if (off + 2 <= rdram_size_) { rdram_[off] = uint8_t(c >> 8); rdram_[off + 1] = uint8_t(c); }
}
void F3dex2Renderer::put_hi_5551(int hx, int hy, uint16_t c) {
    if (!hi_fb_cur_) return;
    const int hiw = 320 * res_scale_, hih = 240 * res_scale_;
    if (hx < 0 || hy < 0 || hx >= hiw || hy >= hih) return;
    (*hi_fb_cur_)[size_t(hy) * size_t(hiw) + size_t(hx)] = bgra_from_5551(c);
    if (res_scale_ == 1) write_rdram_mirror(hx, hy, c);
}

// ---------------------------------------------------------------------------------------------
// Matrices / vertices
// ---------------------------------------------------------------------------------------------
void F3dex2Renderer::load_matrix(uint32_t phys, Mat4& out) const {
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            const int16_t hi = int16_t(be16(rdram_ + phys + (i * 4 + j) * 2));
            const uint16_t lo = be16(rdram_ + phys + 32 + (i * 4 + j) * 2);
            out.m[i][j] = float(hi) + float(lo) / 65536.0f; // s16.16 fixed point
        }
    }
}

static void mat_mul(const float a[4][4], const float b[4][4], float out[4][4]) {
    float t[4][4];
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            t[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j] + a[i][3] * b[3][j];
    std::memcpy(out, t, sizeof(t));
}

void F3dex2Renderer::do_vertices(uint32_t addr, int n, int v0) {
    if (n <= 0 || v0 < 0 || v0 + n > 32 || !valid(addr, uint32_t(n) * 16)) return;
    float mp[4][4];
    if (widescreen_16x9_) {
        // Keep 4:3 horizontal projection scale (matches the games' CPU culling frustum)
        // and increase vertical scale for clean top/bottom overscan that fills widescreen.
        const float yscale = std::max(0.1f, current_aspect_) / (4.0f / 3.0f);
        Mat4 wp = proj_;
        for (int r = 0; r < 4; ++r) wp.m[r][1] *= yscale;
        mat_mul(mv_.m, wp.m, mp);
    } else {
        mat_mul(mv_.m, proj_.m, mp);
    }
    for (int i = 0; i < n; ++i) {
        const uint8_t* p = rdram_ + addr + i * 16;
        const float x = float(int16_t(be16(p))), y = float(int16_t(be16(p + 2))), z = float(int16_t(be16(p + 4)));
        Vtx& v = vtx_[v0 + i];
        v.x = x * mp[0][0] + y * mp[1][0] + z * mp[2][0] + mp[3][0];
        v.y = x * mp[0][1] + y * mp[1][1] + z * mp[2][1] + mp[3][1];
        v.z = x * mp[0][2] + y * mp[1][2] + z * mp[2][2] + mp[3][2];
        v.w = x * mp[0][3] + y * mp[1][3] + z * mp[2][3] + mp[3][3];
        v.s = float(int16_t(be16(p + 8))) / 32.0f * tex_sc_s_;
        v.t = float(int16_t(be16(p + 10))) / 32.0f * tex_sc_t_;
        if (geom_ & G_LIGHTING) {
            float nx = float(int8_t(p[12])) / 127.0f, ny = float(int8_t(p[13])) / 127.0f, nz = float(int8_t(p[14])) / 127.0f;
            const float tx = nx * mv_.m[0][0] + ny * mv_.m[1][0] + nz * mv_.m[2][0];
            const float ty = nx * mv_.m[0][1] + ny * mv_.m[1][1] + nz * mv_.m[2][1];
            const float tz = nx * mv_.m[0][2] + ny * mv_.m[1][2] + nz * mv_.m[2][2];
            const float len = std::sqrt(tx * tx + ty * ty + tz * tz);
            const float inv = len > 1e-6f ? 1.0f / len : 0.0f;
            const Light& amb = lights_[num_lights_];
            float r = amb.r / 255.0f, g = amb.g / 255.0f, b = amb.b / 255.0f;
            for (int l = 0; l < num_lights_; ++l) {
                const float d = (tx * lights_[l].x + ty * lights_[l].y + tz * lights_[l].z) * inv / 127.0f;
                if (d > 0.0f) { r += d * lights_[l].r / 255.0f; g += d * lights_[l].g / 255.0f; b += d * lights_[l].b / 255.0f; }
            }
            v.r = clamp01(r); v.g = clamp01(g); v.b = clamp01(b);
        } else {
            v.r = p[12] / 255.0f; v.g = p[13] / 255.0f; v.b = p[14] / 255.0f;
        }
        v.a = p[15] / 255.0f;
    }
}

// ---------------------------------------------------------------------------------------------
// Triangles
// ---------------------------------------------------------------------------------------------
namespace {
struct ClipV { float x, y, z, w, r, g, b, a, s, t; };
inline ClipV lerp_cv(const ClipV& a, const ClipV& b, float t) {
    return { lerpf(a.x, b.x, t), lerpf(a.y, b.y, t), lerpf(a.z, b.z, t), lerpf(a.w, b.w, t),
             lerpf(a.r, b.r, t), lerpf(a.g, b.g, t), lerpf(a.b, b.b, t), lerpf(a.a, b.a, t),
             lerpf(a.s, b.s, t), lerpf(a.t, b.t, t) };
}
template <class F>
int clip_plane(const ClipV* in, int n, ClipV* out, F dist) {
    int k = 0;
    for (int i = 0; i < n; ++i) {
        const ClipV& cur = in[i]; const ClipV& nxt = in[(i + 1) % n];
        const float dc = dist(cur), dn = dist(nxt);
        if (dc >= 0.0f) out[k++] = cur;
        if ((dc >= 0.0f) != (dn >= 0.0f)) out[k++] = lerp_cv(cur, nxt, dc / (dc - dn));
    }
    return k;
}
} // namespace

void F3dex2Renderer::draw_triangle(int i0, int i1, int i2) {
    if (i0 < 0 || i1 < 0 || i2 < 0 || i0 >= 32 || i1 >= 32 || i2 >= 32) return;
    ClipV poly[10], tmp[10];
    const Vtx* src[3] = { &vtx_[i0], &vtx_[i1], &vtx_[i2] };
    for (int i = 0; i < 3; ++i) {
        const Vtx& v = *src[i];
        const Vtx& fl = *src[0];
        const bool smooth = (geom_ & (f3dex2_ ? 0x00200000u : G_SHADING_SMOOTH)) != 0;
        poly[i] = { v.x, v.y, v.z, v.w, smooth ? v.r : fl.r, smooth ? v.g : fl.g, smooth ? v.b : fl.b, smooth ? v.a : fl.a, v.s, v.t };
    }
    int n = 3;
    ++d_tris_in_;
    const bool inside = poly[0].w > 1e-3f && poly[1].w > 1e-3f && poly[2].w > 1e-3f &&
                        poly[0].z + poly[0].w >= 0 && poly[1].z + poly[1].w >= 0 && poly[2].z + poly[2].w >= 0;
    if (!inside) {
        n = clip_plane(poly, n, tmp, [](const ClipV& v) { return v.z + v.w; });
        if (n < 3) { ++d_rej_clip_; return; }
        n = clip_plane(tmp, n, poly, [](const ClipV& v) { return v.w - 1e-3f; });
        if (n < 3) { ++d_rej_clip_; return; }
    }
    SVtx sv[10];
    for (int i = 0; i < n; ++i) {
        const ClipV& c = poly[i];
        const float oow = 1.0f / c.w;
        sv[i].x = vp_tx_ + c.x * oow * vp_sx_;
        sv[i].y = vp_ty_ - c.y * oow * vp_sy_;
        sv[i].z = clamp01(c.z * oow * 0.5f + 0.5f);
        sv[i].oow = oow;
        sv[i].r = c.r; sv[i].g = c.g; sv[i].b = c.b; sv[i].a = c.a;
        sv[i].so = c.s * oow; sv[i].to = c.t * oow;
        sv[i].fog = compute_fog(sv[i].z);
    }
    for (int i = 1; i + 1 < n; ++i) raster_triangle(sv[0], sv[i], sv[i + 1]);
}

float F3dex2Renderer::compute_fog(float z) const {
    if ((geom_ & G_FOG) == 0) return 0.0f;
    return clamp01((z * float(fog_mul_) + float(fog_off_)) / 255.0f);
}

bool F3dex2Renderer::fog_blend_selected() const {
    return ((other_l_ >> 30) == 3u) || (((other_l_ >> 26) & 3u) == 3u);
}

void F3dex2Renderer::apply_fog(Color& c, float fog_alpha) const {
    if ((geom_ & G_FOG) == 0 || !fog_blend_selected()) return;
    float fr, fg, fb, fa;
    rgba8_to_color(fog_color_, fr, fg, fb, fa);
    const float a = clamp01(fog_alpha);
    c.r = lerpf(c.r, fr, a);
    c.g = lerpf(c.g, fg, a);
    c.b = lerpf(c.b, fb, a);
}

void F3dex2Renderer::raster_triangle(const SVtx& a, const SVtx& b, const SVtx& c) {
    const float area = (b.x - a.x) * (c.y - a.y) - (c.x - a.x) * (b.y - a.y);
    if (std::fabs(area) < 1e-5f) return;
    // Screen space has Y down: area > 0 is clockwise (back-facing), area < 0 is counter-clockwise (front-facing).
    const uint32_t cull_back_bit = f3dex2_ ? 0x00000400u : G_CULL_BACK;
    const uint32_t cull_front_bit = f3dex2_ ? 0x00000200u : G_CULL_FRONT;
    if (area > 0.0f ? (geom_ & cull_back_bit) != 0 : (geom_ & cull_front_bit) != 0) { ++d_rej_cull_; return; }
    ++stat_tris_;

    const int minx = std::max(sc_x0_, int(std::floor(std::min({a.x, b.x, c.x}))));
    const int maxx = std::min(sc_x1_ - 1, int(std::ceil(std::max({a.x, b.x, c.x}))));
    const int miny = std::max(sc_y0_, int(std::floor(std::min({a.y, b.y, c.y}))));
    const int maxy = std::min(sc_y1_ - 1, int(std::ceil(std::max({a.y, b.y, c.y}))));
    if (minx > maxx || miny > maxy) { ++d_rej_off_; return; }
    if ((geom_ & G_FOG) != 0 && fog_blend_selected()) fog_active_this_frame_ = true;
    if (gpu_active()) {
        gpu_->appendTriangle(a, b, c);
        ++d_drawn_;
        return;
    }

    const bool ztest = (geom_ & G_ZBUFFER) && (other_l_ & 0x10u);
    const bool zupd = (geom_ & G_ZBUFFER) && (other_l_ & 0x20u);
    const bool bilerp = ((other_h_ >> 12) & 3u) != 0;
    const bool textured = tex_on_;
    const bool force_bl = (other_l_ & 0x4000u) != 0;
    const float inv_area = 1.0f / area;
    const int hiw = 320 * res_scale_;
    const int rows = maxy - miny + 1;

    // Linear barycentric derivatives along +X avoid recomputing edge functions per pixel.
    const float dw0_dx = (b.y - c.y) * inv_area;
    const float dw1_dx = (c.y - a.y) * inv_area;
    const float dw2_dx = (a.y - b.y) * inv_area;
    const float dz_dx = dw0_dx * a.z + dw1_dx * b.z + dw2_dx * c.z;
    const float doow_dx = dw0_dx * a.oow + dw1_dx * b.oow + dw2_dx * c.oow;
    const float dr_dx = dw0_dx * a.r + dw1_dx * b.r + dw2_dx * c.r;
    const float dg_dx = dw0_dx * a.g + dw1_dx * b.g + dw2_dx * c.g;
    const float db_dx = dw0_dx * a.b + dw1_dx * b.b + dw2_dx * c.b;
    const float da_dx = dw0_dx * a.a + dw1_dx * b.a + dw2_dx * c.a;
    const float dso_dx = dw0_dx * a.so + dw1_dx * b.so + dw2_dx * c.so;
    const float dto_dx = dw0_dx * a.to + dw1_dx * b.to + dw2_dx * c.to;
    const float dfog_dx = dw0_dx * a.fog + dw1_dx * b.fog + dw2_dx * c.fog;
    const float px0 = float(minx) + 0.5f;

    auto process_rows = [&](int y_begin, int y_end, int& drawn_out, int& zfail_out) {
        for (int y = y_begin; y < y_end; ++y) {
            const float py = float(y) + 0.5f;
            const float e0 = (b.x - px0) * (c.y - py) - (b.y - py) * (c.x - px0);
            const float e1 = (c.x - px0) * (a.y - py) - (c.y - py) * (a.x - px0);
            const float e2 = (a.x - px0) * (b.y - py) - (a.y - py) * (b.x - px0);
            float w0 = e0 * inv_area, w1 = e1 * inv_area, w2 = e2 * inv_area;
            float zf = w0 * a.z + w1 * b.z + w2 * c.z;
            float oow = w0 * a.oow + w1 * b.oow + w2 * c.oow;
            float sr = w0 * a.r + w1 * b.r + w2 * c.r;
            float sg = w0 * a.g + w1 * b.g + w2 * c.g;
            float sb = w0 * a.b + w1 * b.b + w2 * c.b;
            float sa = w0 * a.a + w1 * b.a + w2 * c.a;
            float sn = w0 * a.so + w1 * b.so + w2 * c.so;
            float tn = w0 * a.to + w1 * b.to + w2 * c.to;
            float sfog = w0 * a.fog + w1 * b.fog + w2 * c.fog;
            for (int x = minx; x <= maxx; ++x) {
                const float pw0 = w0, pw1 = w1, pw2 = w2;
                const float pz = zf, poow = oow;
                const float pr = sr, pg = sg, pb = sb, pa = sa;
                const float pso = sn, pto = tn, pfog = sfog;
                w0 += dw0_dx; w1 += dw1_dx; w2 += dw2_dx;
                zf += dz_dx; oow += doow_dx;
                sr += dr_dx; sg += dg_dx; sb += db_dx; sa += da_dx;
                sn += dso_dx; tn += dto_dx; sfog += dfog_dx;
                if (pw0 < -1e-4f || pw1 < -1e-4f || pw2 < -1e-4f) continue;

                const uint16_t z14 = uint16_t(clamp01(pz) * 16383.0f);
                const size_t zidx = size_t(y) * size_t(hiw) + size_t(x);
                if (ztest) {
                    const uint16_t zb = z_internal_[zidx];
                    if (z14 > (zb >> 2)) { ++zfail_out; continue; }
                }

                const float inv = poow != 0.0f ? 1.0f / poow : 0.0f;
                const Color shade{pr, pg, pb, pa};
                int32_t s_fx = 0, t_fx = 0;
                if (textured) {
                    s_fx = float_to_fixed16(pso * inv);
                    t_fx = float_to_fixed16(pto * inv);
                }
                Color out = run_combiner_fixed(shade, s_fx, t_fx, tex_tile_, bilerp);
                apply_fog(out, pfog);

                // Alpha handling
                if ((other_l_ & 3u) != 0) {
                    float thr = float((blend_color_) & 0xFF) / 255.0f;
                    if (thr < 0.25f) thr = 0.25f;
                    if (out.a < thr) continue;
                } else if (other_l_ & 0x3000u) {
                    if (out.a < 0.5f) continue;
                }
                if (force_bl && out.a < 0.004f) continue;

                if (zupd) {
                    z_internal_[zidx] = uint16_t(z14 << 2);
                    if (res_scale_ == 1 && zimg_ != 0 && size_t(zimg_) + 320u * 240u * 2u <= rdram_size_) {
                        const uint32_t zoff = zimg_ + (uint32_t(y) * 320u + uint32_t(x)) * 2u;
                        if (zoff + 2 <= rdram_size_) {
                            rdram_[zoff] = uint8_t((z14 << 2) >> 8);
                            rdram_[zoff + 1] = uint8_t(z14 << 2);
                        }
                    }
                }
                write_fragment(x, y, out);
                ++drawn_out;
            }
        }
    };

    int zfail_px = 0, drawn_px = 0;
    if (res_scale_ >= 2 && rows >= 16) {
        const int max_jobs = std::min(scanline_pool().max_jobs(), 8);
        int jobs = std::min(max_jobs, (rows + 7) / 8);
        jobs = std::clamp(jobs, 2, std::min(rows, max_jobs));
        std::array<int, 8> drawn_per{}, zfail_per{};
        auto job = [&](int idx) {
            const int y0 = miny + rows * idx / jobs;
            const int y1 = miny + rows * (idx + 1) / jobs;
            process_rows(y0, y1, drawn_per[idx], zfail_per[idx]);
        };
        scanline_pool().run(jobs, job);
        for (int i = 0; i < jobs; ++i) { drawn_px += drawn_per[i]; zfail_px += zfail_per[i]; }
    } else {
        process_rows(miny, maxy + 1, drawn_px, zfail_px);
    }
    if (drawn_px > 0) ++d_drawn_;
    else if (zfail_px > 0) ++d_rej_z_;
    else ++d_rej_off_;
}

// ---------------------------------------------------------------------------------------------
// Combiner / blender
// ---------------------------------------------------------------------------------------------
void F3dex2Renderer::set_combine(uint32_t w0, uint32_t w1) {
    mux_.rgb[0][0] = (w0 >> 20) & 0xF;  mux_.rgb[0][2] = (w0 >> 15) & 0x1F;
    mux_.alpha[0][0] = (w0 >> 12) & 7;  mux_.alpha[0][2] = (w0 >> 9) & 7;
    mux_.rgb[1][0] = (w0 >> 5) & 0xF;   mux_.rgb[1][2] = w0 & 0x1F;
    mux_.rgb[0][1] = (w1 >> 28) & 0xF;  mux_.rgb[1][1] = (w1 >> 24) & 0xF;
    mux_.alpha[1][0] = (w1 >> 21) & 7;  mux_.alpha[1][2] = (w1 >> 18) & 7;
    mux_.rgb[0][3] = (w1 >> 15) & 7;    mux_.alpha[0][1] = (w1 >> 12) & 7;
    mux_.alpha[0][3] = (w1 >> 9) & 7;   mux_.rgb[1][3] = (w1 >> 6) & 7;
    mux_.alpha[1][1] = (w1 >> 3) & 7;   mux_.alpha[1][3] = w1 & 7;
    mux_t1_ = false;
    for (int c = 0; c < 2; ++c) {
        for (int k = 0; k < 4; ++k) {
            const uint8_t v = mux_.rgb[c][k], av = mux_.alpha[c][k];
            if (v == 2 || (k == 2 && v == 9)) mux_t1_ = true;
            if (av == 2) mux_t1_ = true;
        }
    }
}

F3dex2Renderer::Color F3dex2Renderer::combine_cycle(int cyc, const Color& comb, const Color& t0, const Color& t1, const Color& shade) const {
    float pr, pg, pb, pa, er, eg, eb, ea;
    rgba8_to_color(prim_color_, pr, pg, pb, pa);
    rgba8_to_color(env_color_, er, eg, eb, ea);
    const Color prim{pr, pg, pb, pa}, env{er, eg, eb, ea};
    const auto pick = [&](int code, int ch /*0..2 rgb, 3 alpha*/, bool allow_one_noise) -> float {
        const Color* src = nullptr;
        switch (code) {
            case 0: src = &comb; break; case 1: src = &t0; break; case 2: src = &t1; break;
            case 3: src = &prim; break; case 4: src = &shade; break; case 5: src = &env; break;
            default: break;
        }
        if (src) return ch == 0 ? src->r : ch == 1 ? src->g : ch == 2 ? src->b : src->a;
        (void)allow_one_noise;
        return 0.0f;
    };
    Color out{};
    const uint8_t* rg = mux_.rgb[cyc];
    const uint8_t* al = mux_.alpha[cyc];
    for (int ch = 0; ch < 3; ++ch) {
        float A, B, C, D;
        A = rg[0] == 6 ? 1.0f : rg[0] == 7 ? 0.5f : (rg[0] < 6 ? pick(rg[0], ch, false) : 0.0f);
        B = rg[1] < 6 ? pick(rg[1], ch, false) : 0.0f;
        const int cc = rg[2];
        if (cc < 6) C = pick(cc, ch, false);
        else if (cc == 7) C = comb.a;
        else if (cc == 8) C = t0.a;
        else if (cc == 9) C = t1.a;
        else if (cc == 10) C = prim.a;
        else if (cc == 11) C = shade.a;
        else if (cc == 12) C = env.a;
        else if (cc == 14) C = prim_lodfrac_;
        else C = 0.0f;
        D = rg[3] == 6 ? 1.0f : (rg[3] < 6 ? pick(rg[3], ch, false) : 0.0f);
        (ch == 0 ? out.r : ch == 1 ? out.g : out.b) = clamp01((A - B) * C + D);
    }
    {
        const auto apick = [&](int code) -> float {
            switch (code) { case 0: return comb.a; case 1: return t0.a; case 2: return t1.a; case 3: return prim.a;
                            case 4: return shade.a; case 5: return env.a; case 6: return 1.0f; default: return 0.0f; }
        };
        const float A = apick(al[0]), B = apick(al[1]), D = apick(al[3]);
        float C;
        switch (al[2]) { case 1: C = t0.a; break; case 2: C = t1.a; break; case 3: C = prim.a; break;
                         case 4: C = shade.a; break; case 5: C = env.a; break; case 6: C = prim_lodfrac_; break; default: C = 0.0f; }
        out.a = clamp01((A - B) * C + D);
    }
    return out;
}

F3dex2Renderer::Color F3dex2Renderer::run_combiner(const Color& shade, float s, float t, int tile, bool bilerp) const {
    return run_combiner_fixed(shade, float_to_fixed16(s), float_to_fixed16(t), tile, bilerp);
}

F3dex2Renderer::Color F3dex2Renderer::run_combiner_fixed(const Color& shade, int32_t s_fx, int32_t t_fx, int tile, bool bilerp) const {
    const bool two = cycle_type() == 1;
    const Color tex0 = sample_tile_fixed(tile, s_fx, t_fx, bilerp);
    Color comb{0, 0, 0, 0};
    if (!two) return combine_cycle(0, comb, tex0, tex0, shade);
    const Color tex1 = mux_t1_ ? sample_tile_fixed((tile + 1) & 7, s_fx, t_fx, bilerp) : tex0;
    comb = combine_cycle(0, comb, tex0, tex1, shade);
    const Color tex2 = mux_t1_ ? sample_tile_fixed((tile + 2) & 7, s_fx, t_fx, bilerp) : tex1;
    return combine_cycle(1, comb, tex1, tex2, shade);
}

void F3dex2Renderer::write_fragment(int x, int y, Color c) {
    if (!hi_fb_cur_) return;
    const int hiw = 320 * res_scale_, hih = 240 * res_scale_;
    if (x < 0 || y < 0 || x >= hiw || y >= hih) return;
    if (other_l_ & 0x4000u && c.a < 0.996f) { // FORCE_BL: blend source with framebuffer by alpha
        const uint32_t old = (*hi_fb_cur_)[size_t(y) * size_t(hiw) + size_t(x)];
        const float dr = float((old >> 16) & 0xFF) / 255.0f;
        const float dg = float((old >> 8) & 0xFF) / 255.0f;
        const float db = float(old & 0xFF) / 255.0f;
        c.r = lerpf(dr, c.r, c.a); c.g = lerpf(dg, c.g, c.a); c.b = lerpf(db, c.b, c.a);
    }
    put_hi_5551(x, y, pack5551(c.r, c.g, c.b));
}

// ---------------------------------------------------------------------------------------------
// Texture memory
// ---------------------------------------------------------------------------------------------
void F3dex2Renderer::load_block(uint32_t w0, uint32_t w1) {
    ++tmem_version_;
    const uint32_t uls = (w0 >> 12) & 0xFFF, ult = w0 & 0xFFF;
    const int tile = (w1 >> 24) & 7;
    const uint32_t lrs = (w1 >> 12) & 0xFFF, dxt = w1 & 0xFFF;
    if (lrs < uls || timg_phys_ == 0) return;
    const uint32_t texels = lrs - uls + 1;
    static const uint32_t bits[4] = {4, 8, 16, 32};
    const uint32_t bpt = bits[timg_siz_ & 3];
    const uint32_t src = timg_phys_ + (((ult * timg_w_ + uls) * bpt) >> 3);
    const uint32_t dst = uint32_t(tiles_[tile].tmem) * 8u;
    if (timg_siz_ == 3) {
        for (uint32_t i = 0; i < texels; ++i) {
            const uint32_t sp = src + i * 4;
            if (sp + 4 > rdram_size_) break;
            const uint32_t word = i >> 1;
            const uint32_t swap = (((word * dxt) >> 11) & 1u) ? 4u : 0u;
            const uint32_t d = (dst + i * 2) ^ swap;
            tmem_[d & 0x7FF] = rdram_[sp]; tmem_[(d + 1) & 0x7FF] = rdram_[sp + 1];
            tmem_[(0x800 + d) & 0xFFF] = rdram_[sp + 2]; tmem_[(0x800 + d + 1) & 0xFFF] = rdram_[sp + 3];
        }
        return;
    }
    const uint32_t nbytes = (texels * bpt + 7) >> 3;
    const uint32_t words = (nbytes + 7) >> 3;
    for (uint32_t w = 0; w < words; ++w) {
        const uint32_t swap = (((w * dxt) >> 11) & 1u) ? 4u : 0u;
        for (uint32_t k = 0; k < 8; ++k) {
            const uint32_t sp = src + w * 8 + k;
            if (sp >= rdram_size_) return;
            tmem_[((dst + w * 8 + k) ^ swap) & 0xFFF] = rdram_[sp];
        }
    }
}

void F3dex2Renderer::load_tile(uint32_t w0, uint32_t w1) {
    ++tmem_version_;
    const uint32_t uls = ((w0 >> 12) & 0xFFF) >> 2, ult = (w0 & 0xFFF) >> 2;
    const int tile = (w1 >> 24) & 7;
    const uint32_t lrs = ((w1 >> 12) & 0xFFF) >> 2, lrt = (w1 & 0xFFF) >> 2;
    if (lrs < uls || lrt < ult || timg_phys_ == 0) return;
    TileDesc& td = tiles_[tile];
    td.sl = uint16_t((w0 >> 12) & 0xFFF); td.tl = uint16_t(w0 & 0xFFF);
    td.sh = uint16_t((w1 >> 12) & 0xFFF); td.th = uint16_t(w1 & 0xFFF);
    static const uint32_t bits[4] = {4, 8, 16, 32};
    const uint32_t bpt = bits[timg_siz_ & 3];
    for (uint32_t t = ult; t <= lrt; ++t) {
        const uint32_t row = t - ult;
        const uint32_t dst_row = uint32_t(td.tmem) * 8u + row * uint32_t(td.line) * 8u;
        const uint32_t swap = (row & 1u) ? 4u : 0u;
        if (timg_siz_ == 3) {
            for (uint32_t x = uls; x <= lrs; ++x) {
                const uint32_t sp = timg_phys_ + (t * timg_w_ + x) * 4;
                if (sp + 4 > rdram_size_) return;
                const uint32_t d = (dst_row + (x - uls) * 2) ^ swap;
                tmem_[d & 0x7FF] = rdram_[sp]; tmem_[(d + 1) & 0x7FF] = rdram_[sp + 1];
                tmem_[(0x800 + d) & 0xFFF] = rdram_[sp + 2]; tmem_[(0x800 + d + 1) & 0xFFF] = rdram_[sp + 3];
            }
        } else {
            const uint32_t row_bytes = ((lrs - uls + 1) * bpt + 7) >> 3;
            const uint32_t sp = timg_phys_ + (((t * timg_w_ + uls) * bpt) >> 3);
            for (uint32_t k = 0; k < row_bytes; ++k) {
                if (sp + k >= rdram_size_) return;
                tmem_[((dst_row + k) ^ swap) & 0xFFF] = rdram_[sp + k];
            }
        }
    }
}

void F3dex2Renderer::load_tlut(uint32_t w0, uint32_t w1) {
    ++tmem_version_;
    const int tile = (w1 >> 24) & 7;
    const uint32_t uls = ((w0 >> 12) & 0xFFF) >> 2, ult = (w0 & 0xFFF) >> 2;
    const uint32_t count = ((w1 >> 14) & 0x3FF) + 1;
    if (timg_phys_ == 0) return;
    const uint32_t src = timg_phys_ + (ult * timg_w_ + uls) * 2;
    const uint32_t dst = uint32_t(tiles_[tile].tmem) * 8u;
    tlut_base_ = dst & 0xFFF;
    for (uint32_t i = 0; i < count && i < 256; ++i) {
        if (src + i * 2 + 2 > rdram_size_) break;
        const uint8_t hi = rdram_[src + i * 2], lo = rdram_[src + i * 2 + 1];
        for (uint32_t k = 0; k < 4; ++k) {
            tmem_[(dst + i * 8 + k * 2) & 0xFFF] = hi;
            tmem_[(dst + i * 8 + k * 2 + 1) & 0xFFF] = lo;
        }
    }
}

F3dex2Renderer::Color F3dex2Renderer::fetch_texel(const TileDesc& t, int s, int tt) const {
    const uint32_t row = uint32_t(t.tmem) * 8u + uint32_t(tt) * uint32_t(t.line) * 8u;
    const uint32_t swap = (tt & 1) ? 4u : 0u;
    const bool ia_tlut = ((other_h_ >> 14) & 3u) == 3u;
    const auto palette = [&](uint32_t idx) -> Color {
        const uint32_t pa = (tlut_base_ + (idx & 0xFF) * 8u) & 0xFFF;
        const uint16_t px = uint16_t((tmem_[pa] << 8) | tmem_[(pa + 1) & 0xFFF]);
        if (ia_tlut) { const float i = (px >> 8) / 255.0f; return { i, i, i, (px & 0xFF) / 255.0f }; }
        Color c; unpack5551(px, c.r, c.g, c.b); c.a = (px & 1) ? 1.0f : 0.0f; return c;
    };
    switch (t.siz) {
        case 0: { // 4-bit
            const uint8_t b = tmem_[((row + (uint32_t(s) >> 1)) ^ swap) & 0xFFF];
            const uint8_t nib = (s & 1) ? (b & 0xF) : (b >> 4);
            if (t.fmt == 2) return palette(uint32_t(t.pal) * 16u + nib);
            if (t.fmt == 3) { const float i = float(nib >> 1) / 7.0f; return { i, i, i, (nib & 1) ? 1.0f : 0.0f }; }
            const float i = nib / 15.0f; return { i, i, i, i };
        }
        case 1: { // 8-bit
            const uint8_t b = tmem_[((row + uint32_t(s)) ^ swap) & 0xFFF];
            if (t.fmt == 2) return palette(b);
            if (t.fmt == 3) { const float i = float(b >> 4) / 15.0f; return { i, i, i, float(b & 0xF) / 15.0f }; }
            const float i = b / 255.0f; return { i, i, i, i };
        }
        case 2: { // 16-bit
            const uint32_t a = ((row + uint32_t(s) * 2u) ^ swap) & 0xFFF;
            const uint16_t px = uint16_t((tmem_[a] << 8) | tmem_[(a + 1) & 0xFFF]);
            if (t.fmt == 3) { const float i = (px >> 8) / 255.0f; return { i, i, i, (px & 0xFF) / 255.0f }; }
            if (t.fmt == 2) return palette(px & 0xFF);
            Color c; unpack5551(px, c.r, c.g, c.b); c.a = (px & 1) ? 1.0f : 0.0f; return c;
        }
        default: { // 32-bit RGBA, split across the two TMEM banks
            const uint32_t a = ((row + uint32_t(s) * 2u) ^ swap) & 0x7FF;
            return { tmem_[a] / 255.0f, tmem_[a + 1] / 255.0f, tmem_[0x800 + a] / 255.0f, tmem_[0x800 + a + 1] / 255.0f };
        }
    }
}

bool F3dex2Renderer::use_bilerp(bool state_bilerp) const noexcept {
    if (texture_filter_ == TextureFilterMode::Nearest) return false;
    if (texture_filter_ == TextureFilterMode::Auto) return state_bilerp;
    return true;
}

F3dex2Renderer::Color F3dex2Renderer::sample_tile(int tile, float s, float t, bool bilerp) const {
    return sample_tile_fixed(tile, float_to_fixed16(s), float_to_fixed16(t), bilerp);
}

F3dex2Renderer::Color F3dex2Renderer::sample_tile_fixed(int tile, int32_t s_fx, int32_t t_fx, bool bilerp) const {
    const TileDesc& td = tiles_[tile & 7];
    const int32_t s_tex = s_fx - (int32_t(td.sl) << 14); // td.sl is 10.2 fixed; shift to 16.16
    const int32_t t_tex = t_fx - (int32_t(td.tl) << 14);
    const auto wrap = [](int c, int mask, int mode, int limit) -> int {
        if (mode & 2) { // clamp
            if (limit > 0 && c > limit) c = limit;
            if (c < 0) c = 0;
        }
        if (mask) {
            const int m = 1 << mask;
            if ((mode & 1) && (c & m)) c = ~c;
            c &= (m - 1);
        } else if (c < 0) c = 0;
        return c;
    };
    const int slim = td.sh > td.sl ? ((td.sh - td.sl) >> 2) : 0;
    const int tlim = td.th > td.tl ? ((td.th - td.tl) >> 2) : 0;
    if (!use_bilerp(bilerp)) {
        const int si = wrap(s_tex >> 16, td.masks, td.cms, slim);
        const int ti = wrap(t_tex >> 16, td.maskt, td.cmt, tlim);
        return fetch_texel(td, si, ti);
    }
    const int32_t us = s_tex - 0x8000; // u = s - 0.5 in 16.16
    const int32_t ut = t_tex - 0x8000;
    const int s0 = us >> 16, t0 = ut >> 16;
    const uint32_t fs_i = uint32_t(us & 0xFFFF), ft_i = uint32_t(ut & 0xFFFF);
    const float inv = 1.0f / 65536.0f;
    const float fs = float(fs_i) * inv, ft = float(ft_i) * inv;
    auto fetch_texel_uv = [&](int si, int ti) -> Color {
        return fetch_texel(td, wrap(si, td.masks, td.cms, slim), wrap(ti, td.maskt, td.cmt, tlim));
    };
    // N64 3-point filtering: interpolate across the 3 nearest texels of the split texel quad.
    if (fs_i + ft_i <= 65536u) {
        const Color c00 = fetch_texel_uv(s0, t0);
        const Color c10 = fetch_texel_uv(s0 + 1, t0);
        const Color c01 = fetch_texel_uv(s0, t0 + 1);
        const float w00 = 1.0f - fs - ft;
        return { c00.r * w00 + c10.r * fs + c01.r * ft, c00.g * w00 + c10.g * fs + c01.g * ft,
                 c00.b * w00 + c10.b * fs + c01.b * ft, c00.a * w00 + c10.a * fs + c01.a * ft };
    }
    const Color c11 = fetch_texel_uv(s0 + 1, t0 + 1);
    const Color c10 = fetch_texel_uv(s0 + 1, t0);
    const Color c01 = fetch_texel_uv(s0, t0 + 1);
    const float w11 = fs + ft - 1.0f;
    const float w10 = 1.0f - ft;
    const float w01 = 1.0f - fs;
    return { c11.r * w11 + c10.r * w10 + c01.r * w01, c11.g * w11 + c10.g * w10 + c01.g * w01,
             c11.b * w11 + c10.b * w10 + c01.b * w01, c11.a * w11 + c10.a * w10 + c01.a * w01 };
}

// ---------------------------------------------------------------------------------------------
// Rectangles
// ---------------------------------------------------------------------------------------------
float F3dex2Renderer::rdp_blend_alpha(float comb_alpha) const noexcept {
    // OTHERMODE_L bits 16..31 hold the blender muxes: PPPP AAAA MMMM BBBB (two bits per cycle).
    // In 1-cycle mode use the first cycle's 2-bit select from each nibble.
    const uint32_t p_sel = (other_l_ >> 30) & 3u;
    const uint32_t a_sel = (other_l_ >> 26) & 3u;
    const uint32_t m_sel = (other_l_ >> 22) & 3u;
    const uint32_t b_sel = (other_l_ >> 18) & 3u;
    if (p_sel != 0u || m_sel != 1u || b_sel != 0u) return comb_alpha; // only source-over alpha blend
    if (a_sel == 1u) return float(fog_color_ & 0xFFu) / 255.0f;     // G_BL_A_FOG
    if (a_sel == 3u) return 0.0f;                                   // G_BL_0
    return comb_alpha;                                               // G_BL_A_IN (and shade alpha fallback)
}

void F3dex2Renderer::fill_rect(uint32_t w0, uint32_t w1) {
    int nx1 = int((w0 >> 12) & 0xFFF) >> 2, ny1 = int(w0 & 0xFFF) >> 2;
    int nx0 = int((w1 >> 12) & 0xFFF) >> 2, ny0 = int(w1 & 0xFFF) >> 2;
    const int ct = cycle_type();
    if (ct >= 2) { ++nx1; ++ny1; } // FILL / COPY: lower-right is inclusive
    int x0 = nx0 * res_scale_, y0 = ny0 * res_scale_;
    int x1 = nx1 * res_scale_, y1 = ny1 * res_scale_;
    // Full-screen clears must cover the whole widescreen render target so double-buffered
    // swap targets never keep stale corner pixels. 2D menu overlays (G_TEXRECT and smaller
    // G_FILLRECT boxes) keep the rendered 3D target intact and draw on top of it.
    const bool full_screen_clear = nx0 <= 2 && ny0 <= 2 && nx1 >= 318 && ny1 >= 238;
    const bool full_width_fill = widescreen_16x9_ && nx0 <= 0 && nx1 >= 319;
    const bool depth_target = zimg_ != 0 && cimg_ == zimg_;
    const bool fog_clear_active = ((geom_ & G_FOG) != 0) || fog_active_this_frame_ || fog_active_last_frame_;
    if (widescreen_16x9_ && (full_width_fill || full_screen_clear)) {
        x0 = 0; x1 = hi_width();
    } else {
        x0 = std::max(x0, sc_x0_); x1 = std::min(x1, sc_x1_);
    }
    if (widescreen_16x9_ && full_screen_clear) {
        y0 = 0; y1 = hi_height();
    } else {
        y0 = std::max(y0, sc_y0_); y1 = std::min(y1, sc_y1_);
    }
    ++stat_rects_;
    if (gpu_active()) {
        if (depth_target) return; // GPU depth is cleared once per frame; do not paint Z clears over 3D color
        if (ct == 3 && full_screen_clear && fog_color_set_ && fog_clear_active) {
            float fr, fg, fb, fa;
            rgba8_to_color(fog_color_, fr, fg, fb, fa);
            const Color fogc{fr, fg, fb, 1.0f};
            if (x0 < x1 && y0 < y1 && !gpu_->clearFullTarget(fogc)) gpu_->appendSolidColor(x0, y0, x1, y1, fogc);
            return;
        }
        if (ct == 3 && full_screen_clear && ((fill_color_ >> 16) == (fill_color_ & 0xFFFFu))) {
            const uint16_t hi = uint16_t(fill_color_ >> 16);
            float r, g, b;
            unpack5551(hi, r, g, b);
            if (gpu_->clearFullTarget(Color{r, g, b, 1.0f})) return;
        }
        if (x0 < x1 && y0 < y1) gpu_->appendFill(x0, y0, x1, y1, ct == 3);
        return;
    }
    if (ct == 3 && full_screen_clear && !depth_target && fog_color_set_ && fog_clear_active) {
        float fr, fg, fb, fa;
        rgba8_to_color(fog_color_, fr, fg, fb, fa);
        const uint16_t px = pack5551(fr, fg, fb);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x) put_hi_5551(x, y, px);
        return;
    }
    if (ct == 3) {
        const uint16_t hi = uint16_t(fill_color_ >> 16), lo = uint16_t(fill_color_);
        for (int y = y0; y < y1; ++y)
            for (int x = x0; x < x1; ++x)
                put_hi_5551(x, y, ((x / res_scale_) & 1) ? lo : hi);
        return;
    }
    const Color black{0, 0, 0, 1};
    Color out = run_combiner(black, 0, 0, 0, false);
    if (other_l_ & 0x4000u) out.a = rdp_blend_alpha(out.a);
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) write_fragment(x, y, out);
}

void F3dex2Renderer::tex_rect(uint32_t w0, uint32_t w1, int s0, int t0, int dsdx, int dtdy, bool flip) {
    int xl = int((w1 >> 12) & 0xFFF), yl = int(w1 & 0xFFF);   // upper-left (10.2)
    int xh = int((w0 >> 12) & 0xFFF), yh = int(w0 & 0xFFF);   // lower-right (10.2)
    const int tile = int((w1 >> 24) & 7);
    const int ct = cycle_type();
    const bool copy = ct == 2;
    int nx0 = xl >> 2, ny0 = yl >> 2, nx1 = xh >> 2, ny1 = yh >> 2;
    if (copy) { ++nx1; ++ny1; }
    int x0 = nx0 * res_scale_, y0 = ny0 * res_scale_;
    int x1 = nx1 * res_scale_, y1 = ny1 * res_scale_;
    // Keep 2D HUD proportioned inside the centered 4:3 safe zone for the live display aspect.
    const float ws_xscale = widescreen_16x9_
        ? std::clamp((4.0f / 3.0f) / std::max(0.1f, current_aspect_), 0.25f, 2.0f)
        : 1.0f;
    const float ws_x0 = float(hi_width()) * (1.0f - ws_xscale) * 0.5f;
    if (widescreen_16x9_) {
        x0 = int(std::lround(ws_x0 + float(x0) * ws_xscale));
        x1 = int(std::lround(ws_x0 + float(x1) * ws_xscale));
    }
    const int safe_x0 = widescreen_16x9_ ? std::clamp(int(std::lround(ws_x0)), 0, hi_width()) : 0;
    const int safe_x1 = widescreen_16x9_
        ? std::clamp(int(std::lround(ws_x0 + float(hi_width()) * ws_xscale)), 0, hi_width())
        : hi_width();
    ++stat_rects_;
    const int32_t base_s_fx = int32_t(int64_t(s0) * 2048); // s0/32 texels in 16.16
    const int32_t base_t_fx = int32_t(int64_t(t0) * 2048);
    const auto fixed_step = [](int delta, int denom, int scale, double uv_factor) -> int32_t {
        const double num = double(delta) * 65536.0 * uv_factor;
        const double den = double(denom) * double(scale);
        const double q = (num >= 0.0) ? (num / den + 0.5) : (num / den - 0.5);
        return int32_t(q);
    };
    const double x_uv_factor = widescreen_16x9_ ? (1.0 / double(ws_xscale)) : 1.0;
    const int32_t step_s_fx = fixed_step(dsdx, copy ? 4096 : 1024, res_scale_, x_uv_factor);
    const int32_t step_t_fx = fixed_step(dtdy, 1024, res_scale_, 1.0);
    const Color white{1, 1, 1, 1};
    const bool force_bl = (other_l_ & 0x4000u) != 0;
    const bool state_bilerp = ((other_h_ >> 12) & 3u) != 0;
    const float fog_alpha = compute_fog(0.0f);
    const int ys = std::max(y0, sc_y0_), ye = std::min(y1, sc_y1_);
    const int clip_x0 = widescreen_16x9_
        ? std::clamp(int(std::lround(ws_x0 + float(sc_x0_) * ws_xscale)), safe_x0, safe_x1)
        : sc_x0_;
    const int clip_x1 = widescreen_16x9_
        ? std::clamp(int(std::lround(ws_x0 + float(sc_x1_) * ws_xscale)), safe_x0, safe_x1)
        : sc_x1_;
    const int xs = std::max(x0, clip_x0), xe = std::min(x1, clip_x1);
    if (xs >= xe || ys >= ye) return;
    if ((geom_ & G_FOG) != 0 && fog_blend_selected()) fog_active_this_frame_ = true;
    if (gpu_active()) {
        gpu_->appendTexRect(x0, y0, xs, ys, xe, ye, flip, copy, base_s_fx, base_t_fx, step_s_fx, step_t_fx, tile, state_bilerp);
        return;
    }
    for (int y = ys; y < ye; ++y) {
        int32_t s_fx = flip ? base_s_fx + int32_t(int64_t(y - y0) * step_t_fx)
                            : base_s_fx + int32_t(int64_t(xs - x0) * step_s_fx);
        int32_t t_fx = flip ? base_t_fx + int32_t(int64_t(xs - x0) * step_s_fx)
                            : base_t_fx + int32_t(int64_t(y - y0) * step_t_fx);
        for (int x = xs; x < xe; ++x) {
            const int32_t cur_s = s_fx, cur_t = t_fx;
            if (flip) t_fx += step_s_fx; else s_fx += step_s_fx;
            Color out;
            if (copy) out = sample_tile_fixed(tile, cur_s, cur_t, state_bilerp);
            else out = run_combiner_fixed(white, cur_s, cur_t, tile, state_bilerp);
            apply_fog(out, fog_alpha);
            if (copy) { if (out.a < 0.5f) continue; }
            else if ((other_l_ & 3u) != 0 || (other_l_ & 0x3000u)) { if (out.a < 0.5f) continue; }
            else if (force_bl && out.a < 0.004f) continue;
            write_fragment(x, y, out);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Display list interpreter
// ---------------------------------------------------------------------------------------------
void F3dex2Renderer::run_dl(uint32_t dl_vaddr, int depth) {
    if (depth > 16) return;
    uint32_t pc = resolve_addr(dl_vaddr);
    if (pc == 0) return;

    for (uint32_t n = 0; n < (1u << 20) && size_t(pc) + 8 <= rdram_size_; ++n, pc += 8) {
        const uint32_t w0 = be32(rdram_ + pc), w1 = be32(rdram_ + pc + 4);
        const uint8_t op = uint8_t(w0 >> 24);
        ++stat_cmds_;
        if (f3dex2_) {
            switch (op) {
                case 0xDF: return; // F3DEX2 G_ENDDL
                case 0xDE: // F3DEX2 G_DL
                    ++d_dl_calls_;
                    run_dl(w1, depth + 1);
                    if ((w0 >> 16) & 0xFF) return;
                    continue;
                case 0xDB: { // F3DEX2 G_MOVEWORD
                    const uint8_t idx = uint8_t((w0 >> 16) & 0xFF);
                    const uint32_t off = w0 & 0xFFFF;
                    if (idx == 0x06) { if ((off >> 2) < 16) seg_base_[off >> 2] = w1 & 0x1FFFFFFFu; }
                    else if (idx == 0x02) { num_lights_ = std::clamp(int(w1 / 24u), 0, 7); }
                    else if (idx == 0x08) { fog_mul_ = int16_t(w1 >> 16); fog_off_ = int16_t(w1 & 0xFFFFu); }
                    continue;
                }
                case 0xDC: { // F3DEX2 G_MOVEMEM
                    const uint8_t idx = uint8_t(w0 & 0xFF);
                    const uint32_t ofs = ((w0 >> 8) & 0xFF) * 8u;
                    const uint32_t a = resolve_addr(w1);
                    if (idx == 0x08 && valid(a, 16)) { // G_MV_VIEWPORT
                        const float sx = float(int16_t(be16(rdram_ + a))) / 4.0f, sy = float(int16_t(be16(rdram_ + a + 2))) / 4.0f;
                        const float tx = float(int16_t(be16(rdram_ + a + 8))) / 4.0f, ty = float(int16_t(be16(rdram_ + a + 10))) / 4.0f;
                        if (std::fabs(sx) > 1.0f && std::fabs(sy) > 1.0f) {
                            const float s = float(res_scale_);
                            vp_sx_ = std::fabs(sx) * s; vp_sy_ = std::fabs(sy) * s; vp_tx_ = tx * s; vp_ty_ = ty * s;
                        }
                    } else if (idx == 0x0A && valid(a, 8)) { // G_MV_LIGHT
                        const int li = int(ofs / 24u) - 2;
                        if (li >= 0 && li < 9) {
                            Light& L = lights_[li];
                            L.r = rdram_[a]; L.g = rdram_[a + 1]; L.b = rdram_[a + 2];
                            L.x = int8_t(rdram_[a + 8]); L.y = int8_t(rdram_[a + 9]); L.z = int8_t(rdram_[a + 10]);
                        }
                    }
                    continue;
                }
                case 0xDA: { // F3DEX2 G_MTX (bit 0 = PUSH inverted, bit 1 = LOAD, bit 2 = PROJECTION)
                    const uint8_t p = uint8_t(w0 & 0xFF);
                    const bool push = (p & 1) == 0, load = (p & 2) != 0, proj = (p & 4) != 0;
                    const uint32_t a = resolve_addr(w1);
                    ++d_mtx_cmds_;
                    if (!valid(a, 64)) continue;
                    Mat4 m; load_matrix(a, m);
                    if (proj) {
                        if (load) proj_ = m; else mat_mul(m.m, proj_.m, proj_.m);
                    } else {
                        if (push && mv_sp_ < 10) mv_stack_[mv_sp_++] = mv_;
                        if (load) mv_ = m; else mat_mul(m.m, mv_.m, mv_.m);
                    }
                    continue;
                }
                case 0xD8: { // F3DEX2 G_POPMTX
                    int cnt = int(w1 >> 6); if (cnt < 1) cnt = 1;
                    while (cnt-- > 0 && mv_sp_ > 0) mv_ = mv_stack_[--mv_sp_];
                    continue;
                }
                case 0x01: { // F3DEX2 G_VTX
                    ++d_vtx_cmds_;
                    if (!d_first_vtx_w0_) d_first_vtx_w0_ = w0;
                    const int nn = int((w0 >> 12) & 0xFF);
                    const int v0 = int((w0 >> 1) & 0x7F) - nn;
                    do_vertices(resolve_addr(w1), nn, v0);
                    continue;
                }
                case 0x05: // F3DEX2 G_TRI1
                    ++d_tri_cmds_;
                    draw_triangle(int((w0 >> 16) & 0xFF) / 2, int((w0 >> 8) & 0xFF) / 2, int(w0 & 0xFF) / 2);
                    continue;
                case 0x06: // F3DEX2 G_TRI2
                case 0x07: // F3DEX2 G_QUAD
                    d_tri_cmds_ += 2;
                    draw_triangle(int((w0 >> 16) & 0xFF) / 2, int((w0 >> 8) & 0xFF) / 2, int(w0 & 0xFF) / 2);
                    draw_triangle(int((w1 >> 16) & 0xFF) / 2, int((w1 >> 8) & 0xFF) / 2, int(w1 & 0xFF) / 2);
                    continue;
                case 0xD9: // F3DEX2 G_GEOMETRYMODE
                    geom_ = (geom_ & (w0 & 0x00FFFFFFu)) | w1;
                    if (geom_ & G_FOG) fog_active_this_frame_ = true;
                    continue;
                case 0xE2: case 0xE3: { // F3DEX2 G_SETOTHERMODE_L / _H
                    const uint32_t len = (w0 & 0xFF) + 1u;
                    const uint32_t sft = 32u - ((w0 >> 8) & 0xFF) - len;
                    const uint32_t mask = len >= 32 ? 0xFFFFFFFFu : (((1u << len) - 1u) << sft);
                    uint32_t& reg = (op == 0xE2) ? other_l_ : other_h_;
                    reg = (reg & ~mask) | (w1 & mask);
                    continue;
                }
                case 0xD7: { // F3DEX2 G_TEXTURE
                    tex_on_ = (w0 & 0xFF) != 0;
                    tex_tile_ = int((w0 >> 8) & 7);
                    const uint32_t ss = w1 >> 16, st = w1 & 0xFFFF;
                    tex_sc_s_ = ss == 0xFFFF ? 1.0f : float(ss) / 65536.0f;
                    tex_sc_t_ = st == 0xFFFF ? 1.0f : float(st) / 65536.0f;
                    continue;
                }
                default: break; // fall through to shared RDP commands (0xE4..0xFF)
            }
        }
        switch (op) {
            case 0xB8: return; // G_ENDDL
            case 0x06: // G_DL
                ++d_dl_calls_;
                run_dl(w1, depth + 1);
                if ((w0 >> 16) & 0xFF) return; // G_DL_NOPUSH: branch, never returns here
                break;
            case 0xBC: { // G_MOVEWORD
                const uint8_t idx = uint8_t(w0 & 0xFF);
                const uint32_t off = (w0 >> 8) & 0xFFFF;
                if (idx == 0x06) { if ((off >> 2) < 16) seg_base_[off >> 2] = w1 & 0x1FFFFFFFu; }   // G_MW_SEGMENT
                else if (idx == 0x02) { // G_MW_NUMLIGHT
                    const int nl = int((w1 - 0x80000000u) >> 5) - 1;
                    num_lights_ = std::clamp(nl, 0, 7);
                } else if (idx == 0x08) { // G_MW_FOG
                    fog_mul_ = int16_t(w1 >> 16); fog_off_ = int16_t(w1 & 0xFFFFu);
                }
                break;
            }
            case 0x03: { // G_MOVEMEM (F3DEX1: index in w0 bits 16..23)
                const uint8_t idx = uint8_t((w0 >> 16) & 0xFF);
                const uint32_t a = resolve_addr(w1);
                if (idx == 0x80 && valid(a, 16)) { // G_MV_VIEWPORT
                    const float sx = float(int16_t(be16(rdram_ + a))) / 4.0f, sy = float(int16_t(be16(rdram_ + a + 2))) / 4.0f;
                    const float tx = float(int16_t(be16(rdram_ + a + 8))) / 4.0f, ty = float(int16_t(be16(rdram_ + a + 10))) / 4.0f;
                    if (std::fabs(sx) > 1.0f && std::fabs(sy) > 1.0f) {
                        const float s = float(res_scale_);
                        vp_sx_ = std::fabs(sx) * s; vp_sy_ = std::fabs(sy) * s; vp_tx_ = tx * s; vp_ty_ = ty * s;
                    }
                } else if (idx >= 0x86 && idx <= 0x97 && valid(a, 16)) { // G_MV_LIGHT (pairs)
                    const int li = int(idx - 0x86) / 2;
                    if (li >= 0 && li < 9) {
                        Light& L = lights_[li];
                        L.r = rdram_[a]; L.g = rdram_[a + 1]; L.b = rdram_[a + 2];
                        L.x = int8_t(rdram_[a + 8]); L.y = int8_t(rdram_[a + 9]); L.z = int8_t(rdram_[a + 10]);
                    }
                }
                break;
            }
            case 0x01: { // G_MTX
                const uint8_t p = uint8_t(w0 >> 16);
                const bool proj = (p & 1) != 0, load = (p & 2) != 0, push = (p & 4) != 0; // F3DEX 1.x: PUSH bit is NOT inverted
                const uint32_t a = resolve_addr(w1);
                ++d_mtx_cmds_;
                if (!valid(a, 64)) break;
                Mat4 m; load_matrix(a, m);
                if (proj) {
                    if (load) proj_ = m; else mat_mul(m.m, proj_.m, proj_.m);
                } else {
                    if (push && mv_sp_ < 10) mv_stack_[mv_sp_++] = mv_;
                    if (load) mv_ = m; else mat_mul(m.m, mv_.m, mv_.m);
                }
                break;
            }
            case 0xBD: { // G_POPMTX
                int cnt = int(w1 >> 6); if (cnt < 1) cnt = 1;
                while (cnt-- > 0 && mv_sp_ > 0) mv_ = mv_stack_[--mv_sp_];
                break;
            }
            case 0x04: { // G_VTX
                // F3DEX 1.x: w0 = op | (v0*2)<<16 | n<<10 | (n*16-1)  (e.g. 0x0400103f = 4 verts at v0=0)
                ++d_vtx_cmds_;
                if (!d_first_vtx_w0_) d_first_vtx_w0_ = w0;
                int nn = int((w0 >> 10) & 0x3F);
                int v0 = int((w0 >> 17) & 0x7F);
                if (int(w0 & 0x3FF) != nn * 16 - 1 && int(w0 & 0x3FF) != nn * 16) { // unexpected length field: try F3DEX2 layout
                    nn = int((w0 >> 12) & 0xFF);
                    v0 = int((w0 >> 1) & 0x7F) - nn;
                }
                do_vertices(resolve_addr(w1), nn, v0);
                break;
            }
            case 0xBF: // G_TRI1
                ++d_tri_cmds_;
                draw_triangle(int((w1 >> 16) & 0xFF) / 2, int((w1 >> 8) & 0xFF) / 2, int(w1 & 0xFF) / 2);
                break;
            case 0xB1: // G_TRI2
                d_tri_cmds_ += 2;
                draw_triangle(int((w0 >> 16) & 0xFF) / 2, int((w0 >> 8) & 0xFF) / 2, int(w0 & 0xFF) / 2);
                draw_triangle(int((w1 >> 16) & 0xFF) / 2, int((w1 >> 8) & 0xFF) / 2, int(w1 & 0xFF) / 2);
                break;
            case 0xB5: { // G_QUAD
                const int a = int((w1 >> 24) & 0xFF) / 2, b = int((w1 >> 16) & 0xFF) / 2, c = int((w1 >> 8) & 0xFF) / 2, d = int(w1 & 0xFF) / 2;
                draw_triangle(a, b, c); draw_triangle(a, c, d);
                break;
            }
            case 0xB7: geom_ |= w1; if (geom_ & G_FOG) fog_active_this_frame_ = true; break;   // G_SETGEOMETRYMODE
            case 0xB6: geom_ &= ~w1; break;  // G_CLEARGEOMETRYMODE
            case 0xB9: case 0xBA: {          // G_SETOTHERMODE_L / _H
                const uint32_t sft = (w0 >> 8) & 0xFF, len = w0 & 0xFF;
                const uint32_t mask = len >= 32 ? 0xFFFFFFFFu : (((1u << len) - 1u) << sft);
                uint32_t& reg = (op == 0xB9) ? other_l_ : other_h_;
                reg = (reg & ~mask) | (w1 & mask);
                break;
            }
            case 0xEF: other_h_ = (other_h_ & 0xFF000000u) | (w0 & 0x00FFFFFFu); other_l_ = w1; break; // G_RDPSETOTHERMODE
            case 0xBB: { // G_TEXTURE
                tex_on_ = (w0 & 0xFF) != 0;
                tex_tile_ = int((w0 >> 8) & 7);
                const uint32_t ss = w1 >> 16, st = w1 & 0xFFFF;
                tex_sc_s_ = ss == 0xFFFF ? 1.0f : float(ss) / 65536.0f;
                tex_sc_t_ = st == 0xFFFF ? 1.0f : float(st) / 65536.0f;
                break;
            }
            case 0xFD: // G_SETTIMG
                timg_fmt_ = (w0 >> 21) & 7; timg_siz_ = (w0 >> 19) & 3;
                timg_w_ = (w0 & 0xFFF) + 1; timg_phys_ = resolve_addr(w1);
                break;
            case 0xFE: zimg_ = resolve_addr(w1); break; // G_SETZIMG
            case 0xFF: { // G_SETCIMG
                const uint32_t addr = resolve_addr(w1);
                cimg_siz_ = (w0 >> 19) & 3; cimg_w_ = (w0 & 0xFFF) + 1;
                cimg_ = addr;
                if (addr != zimg_ && addr != 0x00300000u && addr >= 0x10000u && cimg_siz_ == 2 && active_fb_) *active_fb_ = addr;
                if (cimg_siz_ == 2 && addr >= 0x400u) select_hi_fb(addr);
                break;
            }
            case 0xF5: { // G_SETTILE
                TileDesc& t = tiles_[(w1 >> 24) & 7];
                t.fmt = (w0 >> 21) & 7; t.siz = (w0 >> 19) & 3; t.line = (w0 >> 9) & 0x1FF; t.tmem = w0 & 0x1FF;
                t.pal = (w1 >> 20) & 0xF; t.cmt = (w1 >> 18) & 3; t.maskt = (w1 >> 14) & 0xF;
                t.cms = (w1 >> 8) & 3; t.masks = (w1 >> 4) & 0xF;
                break;
            }
            case 0xF2: { // G_SETTILESIZE
                TileDesc& t = tiles_[(w1 >> 24) & 7];
                t.sl = (w0 >> 12) & 0xFFF; t.tl = w0 & 0xFFF; t.sh = (w1 >> 12) & 0xFFF; t.th = w1 & 0xFFF;
                break;
            }
            case 0xF0: load_tlut(w0, w1); break;   // G_LOADTLUT
            case 0xF3: load_block(w0, w1); break;  // G_LOADBLOCK
            case 0xF4: load_tile(w0, w1); break;   // G_LOADTILE
            case 0xF6: fill_rect(w0, w1); break;   // G_FILLRECT
            case 0xF7: fill_color_ = w1; break;    // G_SETFILLCOLOR
            case 0xF8: fog_color_ = w1; fog_color_set_ = true; break; // G_SETFOGCOLOR
            case 0xF9: blend_color_ = w1; break;   // G_SETBLENDCOLOR
            case 0xFA: prim_color_ = w1; prim_lodfrac_ = float(w0 & 0xFF) / 255.0f; break; // G_SETPRIMCOLOR
            case 0xFB: env_color_ = w1; break;     // G_SETENVCOLOR
            case 0xFC: set_combine(w0 & 0x00FFFFFFu, w1); break; // G_SETCOMBINE
            case 0xED: { // G_SETSCISSOR (lower-right is inclusive)
                const int raw_x0 = int((w0 >> 12) & 0xFFF) >> 2;
                const int raw_y0 = int(w0 & 0xFFF) >> 2;
                const int raw_x1 = int((w1 >> 12) & 0xFFF) >> 2;
                const int raw_y1 = int(w1 & 0xFFF) >> 2;
                sc_x0_ = std::clamp(raw_x0 * res_scale_, 0, hi_width());
                sc_y0_ = std::clamp(raw_y0 * res_scale_, 0, hi_height());
                sc_x1_ = std::clamp((raw_x1 + 1) * res_scale_, 0, hi_width());
                sc_y1_ = std::clamp((raw_y1 + 1) * res_scale_, 0, hi_height());
                if (widescreen_16x9_ && raw_x0 <= 0 && raw_x1 >= 319) {
                    sc_x0_ = 0; sc_x1_ = hi_width();
                }
                break;
            }
            case 0xE4: case 0xE5: { // G_TEXRECT / G_TEXRECTFLIP (followed by RDPHALF_1/2 words)
                int s0 = 0, t0 = 0, dsdx = 1024, dtdy = 1024;
                for (int k = 0; k < 2 && size_t(pc) + 16 <= rdram_size_; ++k) {
                    const uint8_t nop = rdram_[pc + 8];
                    const uint32_t hw = be32(rdram_ + pc + 12);
                    if (nop == 0xB4 || nop == 0xE1) { s0 = int16_t(hw >> 16); t0 = int16_t(hw & 0xFFFF); pc += 8; }
                    else if (nop == 0xB3 || nop == 0xF1) { dsdx = int16_t(hw >> 16); dtdy = int16_t(hw & 0xFFFF); pc += 8; }
                    else break;
                }
                tex_rect(w0, w1, s0, t0, dsdx, dtdy, op == 0xE5);
                break;
            }
            default: break; // syncs, noops, RDPHALF, CULLDL, BRANCH_Z, etc. do not affect output here
        }
    }
}

} // namespace n64_rt

