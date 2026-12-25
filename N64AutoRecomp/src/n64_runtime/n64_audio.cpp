#include "n64_runtime/n64_audio.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>

#else
#include <thread>
#include <chrono>
using HWAVEOUT = void*;
struct WAVEHDR { char* lpData = nullptr; uint32_t dwBufferLength = 0; };
namespace n64_rt {
void n64_sdl3_submit_audio(const int16_t* stereo_pcm, size_t byte_len, uint32_t rate_hz);
int n64_sdl3_queued_bytes();
void n64_sdl3_close_audio();
}
#endif

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <string>

#pragma comment(lib, "winmm.lib")

namespace n64_rt {

struct N64AudioSystem::WaveSlot {
    WAVEHDR hdr{};
    std::array<uint8_t, kWaveBlockBytes> pcm{};
    bool prepared = false;
};

#ifdef _WIN32
struct N64AudioSystem::WaveOutCallback {
    static void CALLBACK proc(HWAVEOUT hwo, UINT uMsg, DWORD_PTR dwInstance,
                              DWORD_PTR dwParam1, DWORD_PTR /*dwParam2*/) {
        if (uMsg != WOM_DONE) return;
        auto* self = reinterpret_cast<N64AudioSystem*>(dwInstance);
        auto* hdr = reinterpret_cast<WAVEHDR*>(dwParam1);
        if (!self || !hdr) return;

        self->active_callbacks_.fetch_add(1, std::memory_order_acq_rel);
        if (!self->closing_.load(std::memory_order_acquire)) {
            self->on_wave_block_done(hwo, hdr);
        }
        self->active_callbacks_.fetch_sub(1, std::memory_order_acq_rel);
    }
};

#else
struct N64AudioSystem::WaveOutCallback {};
#endif

namespace {

inline int16_t clamp_s16(int32_t v) noexcept {
    return static_cast<int16_t>(std::clamp<int32_t>(v, -32768, 32767));
}

inline int16_t clamp_s16(int64_t v) noexcept {
    return static_cast<int16_t>(std::clamp<int64_t>(v, -32768ll, 32767ll));
}

// Smooth soft limiter above +-28000 so loud polyphonic peaks never hard-clip into harsh buzz
inline int16_t soft_limit_s16(float x) noexcept {
    constexpr float kKnee = 28000.0f;
    constexpr float kHeadroom = 4767.0f; // 32767 - 28000
    const float ax = std::fabs(x);
    if (ax <= kKnee) {
        return clamp_s16(static_cast<int32_t>(std::lrintf(x)));
    }
    const float excess = (ax - kKnee) / kHeadroom;
    const float limited = kKnee + kHeadroom * std::tanh(excess);
    const float signed_val = (x < 0.0f) ? -limited : limited;
    return clamp_s16(static_cast<int32_t>(std::lrintf(signed_val)));
}

inline uint32_t rd_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |
           static_cast<uint32_t>(p[3]);
}

inline void wr_be32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(v & 0xFFu);
}

inline int16_t rd_be16(const uint8_t* p) noexcept {
    return static_cast<int16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
}

inline void wr_be16(uint8_t* p, int16_t v) noexcept {
    const uint16_t u = static_cast<uint16_t>(v);
    p[0] = static_cast<uint8_t>((u >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(u & 0xFFu);
}

} // namespace

#ifdef _WIN32
N64AudioSystem::N64AudioSystem() : wave_slots_(kWaveBlockCount) {
    // Request 1ms Windows scheduler resolution so 60Hz VI pacing and waveOut streaming never oversleep 15.6ms
    if (timeBeginPeriod(1) == TIMERR_NOERROR) {
        timer_period_active_ = true;
    }
    // Default predictor 0 fallback (1st-order DC hold) before A_LOADADPCM runs
    for (int i = 0; i < 8; ++i) {
        adpcm_book_[i] = 0;
        adpcm_book_[8 + i] = 2048;
    }
}

N64AudioSystem::~N64AudioSystem() {
    close_waveout();
    if (timer_period_active_) {
        timeEndPeriod(1);
        timer_period_active_ = false;
    }
}

uint32_t N64AudioSystem::normalize_waveout_rate(uint32_t hz) noexcept {
    // Keep waveOut permanently open at 22050 Hz (or 32000 Hz if requested > 26000 Hz)
    return (hz > 26000u) ? 32000u : 22050u;
}

void N64AudioSystem::close_waveout() {
    HWAVEOUT hwo = nullptr;
    {
        std::lock_guard<std::mutex> dev_lock(device_mutex_);
        if (!hwaveout_) return;
        closing_.store(true, std::memory_order_release);
        hwo = static_cast<HWAVEOUT>(hwaveout_);
        hwaveout_ = nullptr;
        opened_rate_ = 0;
    }

    // Reset outside mutexes so synchronous WOM_DONE callbacks see closing_ == true and return immediately
    waveOutReset(hwo);
    while (active_callbacks_.load(std::memory_order_acquire) > 0) {
        Sleep(1);
    }

    {
        std::lock_guard<std::mutex> dev_lock(device_mutex_);
        for (auto& slot : wave_slots_) {
            if (slot.prepared) {
                waveOutUnprepareHeader(hwo, &slot.hdr, sizeof(WAVEHDR));
                slot.prepared = false;
            }
            slot.hdr = WAVEHDR{};
        }
    }

    waveOutClose(hwo);

    {
        std::lock_guard<std::mutex> ring_lock(ring_mutex_);
        ring_read_ = 0;
        ring_write_ = 0;
        ring_count_ = 0;
        last_out_l_ = 0;
        last_out_r_ = 0;
        pending_ai_buf_sizes_.clear();
        completed_buffers_ = 0;
        dc_in_l_ = dc_in_r_ = 0.0f;
        dc_out_l_ = dc_out_r_ = 0.0f;
    }

    closing_.store(false, std::memory_order_release);
}

bool N64AudioSystem::ensure_waveout_open(uint32_t target_hw_rate) {
    const uint32_t hw_rate = normalize_waveout_rate(target_hw_rate);
    {
        std::lock_guard<std::mutex> dev_lock(device_mutex_);
        if (hwaveout_ && opened_rate_ == hw_rate) {
            return true;
        }
    }

    close_waveout();

    std::lock_guard<std::mutex> dev_lock(device_mutex_);
    if (hwaveout_ && opened_rate_ == hw_rate) {
        return true;
    }

    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = hw_rate;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = static_cast<WORD>((wfx.nChannels * wfx.wBitsPerSample) / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    wfx.cbSize = 0;

    HWAVEOUT hwo = nullptr;
    if (waveOutOpen(&hwo, WAVE_MAPPER, &wfx,
                    reinterpret_cast<DWORD_PTR>(&WaveOutCallback::proc),
                    reinterpret_cast<DWORD_PTR>(this),
                    CALLBACK_FUNCTION) != MMSYSERR_NOERROR || !hwo) {
        return false;
    }

    closing_.store(false, std::memory_order_release);
    hwaveout_ = hwo;
    opened_rate_ = hw_rate;

    // Prepare and immediately submit all 4 fixed 4096-byte silence-primed blocks
    // so the hardware stream runs continuously and never stops or starves between game frames.
    for (auto& slot : wave_slots_) {
        slot.pcm.fill(0);
        slot.hdr = WAVEHDR{};
        slot.hdr.lpData = reinterpret_cast<LPSTR>(slot.pcm.data());
        slot.hdr.dwBufferLength = static_cast<DWORD>(kWaveBlockBytes);
        if (waveOutPrepareHeader(hwo, &slot.hdr, sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            slot.prepared = true;
            waveOutWrite(hwo, &slot.hdr, sizeof(WAVEHDR));
        } else {
            slot.prepared = false;
        }
    }

    logged_waveout_open_ = true;
    return true;
}

#else
namespace { std::thread g_n64_audio_thread; }
N64AudioSystem::N64AudioSystem() : wave_slots_(kWaveBlockCount) {
    for (int i = 0; i < 8; ++i) { adpcm_book_[i] = 0; adpcm_book_[8 + i] = 2048; }
}
N64AudioSystem::~N64AudioSystem() { close_waveout(); }
uint32_t N64AudioSystem::normalize_waveout_rate(uint32_t hz) noexcept { return (hz > 26000u) ? 32000u : 22050u; }
void N64AudioSystem::close_waveout() {
    closing_.store(true, std::memory_order_release);
    if (g_n64_audio_thread.joinable()) g_n64_audio_thread.join();
    hwaveout_ = nullptr;
    opened_rate_ = 0;
    n64_sdl3_close_audio();
    std::lock_guard<std::mutex> ring_lock(ring_mutex_);
    ring_read_ = ring_write_ = ring_count_ = 0;
    last_out_l_ = last_out_r_ = 0;
    pending_ai_buf_sizes_.clear();
    completed_buffers_ = 0;
    closing_.store(false, std::memory_order_release);
}
bool N64AudioSystem::ensure_waveout_open(uint32_t target_hw_rate) {
    const uint32_t hw_rate = normalize_waveout_rate(target_hw_rate);
    if (hwaveout_ && opened_rate_ == hw_rate) return true;
    close_waveout();
    closing_.store(false, std::memory_order_release);
    hwaveout_ = reinterpret_cast<void*>(uintptr_t(1));
    opened_rate_ = hw_rate;
    wave_slots_[0].pcm.fill(0);
    wave_slots_[0].hdr.lpData = reinterpret_cast<char*>(wave_slots_[0].pcm.data());
    wave_slots_[0].hdr.dwBufferLength = uint32_t(kWaveBlockBytes);
    g_n64_audio_thread = std::thread([this, hw_rate]() {
        std::vector<int16_t> chunk(kWaveBlockFrames * 2u);
        const int max_hw_queue = int(hw_rate) * 4 / 12; // ~83 ms max hardware queue
        while (!closing_.load(std::memory_order_acquire)) {
            if (n64_sdl3_queued_bytes() > max_hw_queue) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                continue;
            }
            size_t to_pull = 0;
            {
                std::lock_guard<std::mutex> lock(ring_mutex_);
                to_pull = std::min<size_t>(ring_count_, kWaveBlockFrames);
                for (size_t i = 0; i < to_pull; ++i) {
                    const StereoFrame f = ring_samples_[ring_read_];
                    ring_read_ = (ring_read_ + 1u) & (kRingCapacityFrames - 1u);
                    chunk[i * 2u + 0u] = f.l;
                    chunk[i * 2u + 1u] = f.r;
                    last_out_l_ = f.l;
                    last_out_r_ = f.r;
                }
                ring_count_ -= to_pull;
                uint32_t consumed_bytes = static_cast<uint32_t>(to_pull * 4u);
                while (consumed_bytes > 0 && !pending_ai_buf_sizes_.empty()) {
                    uint32_t& front_bytes = pending_ai_buf_sizes_.front();
                    if (consumed_bytes >= front_bytes) {
                        consumed_bytes -= front_bytes;
                        pending_ai_buf_sizes_.pop_front();
                        ++completed_buffers_;
                    } else {
                        front_bytes -= consumed_bytes;
                        consumed_bytes = 0;
                    }
                }
            }
            if (to_pull > 0) {
                n64_sdl3_submit_audio(chunk.data(), to_pull * 4u, hw_rate);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        }
    });
    return true;
}
#endif

void N64AudioSystem::on_wave_block_done(void* hwo_ptr, void* hdr_ptr) {
    HWAVEOUT hwo = static_cast<HWAVEOUT>(hwo_ptr);
    WAVEHDR* hdr = static_cast<WAVEHDR*>(hdr_ptr);
    int16_t* dst = reinterpret_cast<int16_t*>(hdr->lpData);

    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        const size_t avail = ring_count_;
        const size_t to_pull = std::min<size_t>(avail, kWaveBlockFrames);

        for (size_t i = 0; i < to_pull; ++i) {
            const StereoFrame f = ring_samples_[ring_read_];
            ring_read_ = (ring_read_ + 1u) & (kRingCapacityFrames - 1u);
            dst[i * 2u + 0u] = f.l;
            dst[i * 2u + 1u] = f.r;
            last_out_l_ = f.l;
            last_out_r_ = f.r;
        }
        ring_count_ -= to_pull;

        if (to_pull < kWaveBlockFrames) {
            if (waveout_buffers_queued_ > 4) ++underrun_count_;
            // Smoothly ramp last sample to 0 over 32 samples and zero-pad the rest (never reset dc_out_*)
            const size_t rem = kWaveBlockFrames - to_pull;
            const size_t ramp_len = std::min<size_t>(rem, 32u);
            if (last_out_l_ != 0 || last_out_r_ != 0) {
                const float start_l = static_cast<float>(last_out_l_);
                const float start_r = static_cast<float>(last_out_r_);
                for (size_t i = 0; i < ramp_len; ++i) {
                    const float gain = static_cast<float>(ramp_len - 1u - i) / static_cast<float>(ramp_len);
                    dst[(to_pull + i) * 2u + 0u] = clamp_s16(static_cast<int32_t>(std::lrintf(start_l * gain)));
                    dst[(to_pull + i) * 2u + 1u] = clamp_s16(static_cast<int32_t>(std::lrintf(start_r * gain)));
                }
                if (rem > ramp_len) {
                    std::memset(dst + (to_pull + ramp_len) * 2u, 0, (rem - ramp_len) * 4u);
                }
                last_out_l_ = 0;
                last_out_r_ = 0;
            } else {
                std::memset(dst + to_pull * 2u, 0, rem * 4u);
            }
        }

        // Advance OS_EVENT_AI completion counter byte-accurately per completed N64 AI buffer
        uint32_t consumed = static_cast<uint32_t>(to_pull * 4u);
        while (consumed > 0u && !pending_ai_buf_sizes_.empty()) {
            uint32_t& front = pending_ai_buf_sizes_.front();
            if (consumed >= front) {
                consumed -= front;
                pending_ai_buf_sizes_.pop_front();
                ++completed_buffers_;
            } else {
                front -= consumed;
                consumed = 0u;
            }
        }
        if (ring_count_ == 0u && !pending_ai_buf_sizes_.empty()) {
            completed_buffers_ += static_cast<uint32_t>(pending_ai_buf_sizes_.size());
            pending_ai_buf_sizes_.clear();
        }
    }

    if (!closing_.load(std::memory_order_acquire)) {
#ifdef _WIN32
        hdr->dwBufferLength = static_cast<DWORD>(kWaveBlockBytes);
        waveOutWrite(hwo, hdr, sizeof(WAVEHDR));
#else
        (void)hwo; (void)hdr;
#endif
    }
}

uint32_t N64AudioSystem::set_frequency(uint32_t target_hz) {
    if (target_hz == 0) target_hz = 22050u;
    uint32_t dacrate = static_cast<uint32_t>(static_cast<float>(kN64ViNTSCClock) / static_cast<float>(target_hz) + 0.5f);
    if (dacrate < 132u) dacrate = 132u;
    const uint32_t actual_hz = kN64ViNTSCClock / dacrate;

    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        sample_rate_ = std::clamp(actual_hz, 8000u, 48000u);
    }
    ensure_waveout_open(actual_hz);
    return actual_hz;
}

void N64AudioSystem::set_dacrate(uint32_t dacrate_reg) {
    const uint32_t dacrate = (dacrate_reg & 0x3FFFu) + 1u;
    const uint32_t actual_hz = std::clamp(kN64ViNTSCClock / dacrate, 8000u, 48000u);

    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        sample_rate_ = actual_hz;
    }
    ensure_waveout_open(actual_hz);
}

int32_t N64AudioSystem::enqueue_next_buffer(const uint8_t* rdram, size_t rdram_size,
                                            uint32_t addr_vaddr_or_phys, uint32_t len_bytes) {
    if (static_cast<int32_t>(len_bytes) <= 0 || len_bytes > 0x10000u) return 0;
    const uint32_t phys = addr_vaddr_or_phys & 0x1FFFFFFFu;
    len_bytes &= ~3u;
    if (!rdram || len_bytes == 0 || phys >= rdram_size) return 0;
    if (phys + len_bytes > rdram_size) {
        len_bytes = static_cast<uint32_t>((rdram_size - phys) & ~size_t(3));
    }
    const uint32_t total_frames = len_bytes / 4u;
    if (total_frames == 0) return 0;

    uint32_t cur_rate = 22050u;
    {
        std::lock_guard<std::mutex> lock(ring_mutex_);
        cur_rate = sample_rate_;
    }
    if (!ensure_waveout_open(cur_rate)) return 0;

    const uint8_t* src_base = rdram + phys;
    constexpr float kDcAlpha = 0.995f;

    std::lock_guard<std::mutex> lock(ring_mutex_);
    pending_ai_buf_sizes_.push_back(len_bytes);
    ++waveout_buffers_queued_;
    int32_t peak_sample = 0;
    uint64_t nonzero_samples = 0;

    for (uint32_t i = 0; i < total_frames; ++i) {
        const uint8_t* sp = src_base + i * 4u;
        const int16_t raw_l = rd_be16(sp + 0u);
        const int16_t raw_r = rd_be16(sp + 2u);
        const float in_l = static_cast<float>(raw_l);
        const float in_r = static_cast<float>(raw_r);
        const int32_t al = raw_l < 0 ? -static_cast<int32_t>(raw_l) : static_cast<int32_t>(raw_l);
        const int32_t ar = raw_r < 0 ? -static_cast<int32_t>(raw_r) : static_cast<int32_t>(raw_r);
        if (al > peak_sample) peak_sample = al;
        if (ar > peak_sample) peak_sample = ar;
        if (raw_l != 0 || raw_r != 0) ++nonzero_samples;

        // Continuous 1-pole DC-offset removal filter: y[n] = x[n] - x[n-1] + R * y[n-1]
        const float out_l = (in_l - dc_in_l_) + kDcAlpha * dc_out_l_;
        const float out_r = (in_r - dc_in_r_) + kDcAlpha * dc_out_r_;
        dc_in_l_ = in_l;
        dc_in_r_ = in_r;
        dc_out_l_ = out_l;
        dc_out_r_ = out_r;

        const StereoFrame frame{ soft_limit_s16(out_l), soft_limit_s16(out_r) };
        if (ring_count_ >= kRingCapacityFrames) {
            // Overwrite oldest sample if ring ever reaches capacity (never block main thread)
            ring_read_ = (ring_read_ + 1u) & (kRingCapacityFrames - 1u);
            --ring_count_;
        }
        int16_t stereo_pair[2] = { frame.l, frame.r };
        audio_hub_.mix_staged_audio(stereo_pair, 1);
        audio_hub_.record_output_pcm(stereo_pair, 1, cur_rate);
        ring_samples_[ring_write_] = StereoFrame{ stereo_pair[0], stereo_pair[1] };
        ring_write_ = (ring_write_ + 1u) & (kRingCapacityFrames - 1u);
        ++ring_count_;
    }

    {
        static std::atomic<int> enq_dbg{0};
        const int n = enq_dbg.fetch_add(1, std::memory_order_relaxed);
        if (n < 20 || (n % 200) == 0) {
            std::ofstream ad("audio_diag.log", std::ios::app);
            if (ad) ad << std::format("[ENQ] n={} addr={:#010x} len={} peak={} nonzero={}/{}\n", n, addr_vaddr_or_phys, len_bytes, peak_sample, nonzero_samples, total_frames);
        }
    }
    // Cap buffered latency: if ring_count_ ever exceeds 8,192 stereo frames (~370 ms @ 22050 Hz),
    // trim back to ~65 ms (1,440 frames = 5,760 bytes) with a 64-sample cosine crossfade.
    constexpr size_t kMaxBufferedFrames = 8192u;
    constexpr size_t kTargetTrimFrames = 1440u; // 5,760 bytes (~65 ms @ 22050 Hz)
    if (ring_count_ > kMaxBufferedFrames) {
        ++overflow_trim_count_;
        constexpr size_t kXfadeLen = 64u;
        constexpr float kPi = 3.14159265358979323846f;
        std::array<StereoFrame, kXfadeLen> old_head{};
        for (size_t i = 0; i < kXfadeLen; ++i) {
            old_head[i] = ring_samples_[(ring_read_ + i) & (kRingCapacityFrames - 1u)];
        }
        const size_t drop = ring_count_ - kTargetTrimFrames;
        ring_read_ = (ring_read_ + drop) & (kRingCapacityFrames - 1u);
        ring_count_ -= drop;
        for (size_t i = 0; i < kXfadeLen && i < ring_count_; ++i) {
            const size_t idx = (ring_read_ + i) & (kRingCapacityFrames - 1u);
            const StereoFrame dst_f = ring_samples_[idx];
            const float w = 0.5f * (1.0f - std::cos(kPi * static_cast<float>(i + 1u) / static_cast<float>(kXfadeLen)));
            const float l = static_cast<float>(old_head[i].l) * (1.0f - w) + static_cast<float>(dst_f.l) * w;
            const float r = static_cast<float>(old_head[i].r) * (1.0f - w) + static_cast<float>(dst_f.r) * w;
            ring_samples_[idx] = StereoFrame{
                clamp_s16(static_cast<int32_t>(std::lrintf(l))),
                clamp_s16(static_cast<int32_t>(std::lrintf(r)))
            };
        }
    }

    return 0;
}

uint32_t N64AudioSystem::get_remaining_bytes() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    const uint32_t ring_bytes = static_cast<uint32_t>(ring_count_ * 4u);
    // Maintain an 8,192-byte (~93 ms @ 22050 Hz stereo, 2 full WOM_DONE blocks) cushion floor
    // so heavy 3D scenes never drain ring_samples_ while keeping audio latency under 100 ms.
    const uint32_t n64_rate = sample_rate_ ? sample_rate_ : 22050u;
    const uint32_t nominal_frame_bytes = ((n64_rate / 60u) * 4u) & ~3u;
    constexpr uint32_t kTargetFloorBytes = 8192u;
    if (ring_bytes <= kTargetFloorBytes) {
        return 0;
    }
    const uint32_t excess = (ring_bytes - kTargetFloorBytes) & ~3u;
    return std::min<uint32_t>(excess, nominal_frame_bytes);
}

uint32_t N64AudioSystem::get_status() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    if (ring_count_ >= kRingCapacityFrames - kWaveBlockFrames) {
        return 0xC0000000u; // AI_STATUS_FIFO_FULL | AI_STATUS_DMA_BUSY
    }
    return (ring_count_ > 0) ? 0x40000000u : 0u;
}

uint32_t N64AudioSystem::poll_completed_buffers() {
    std::lock_guard<std::mutex> lock(ring_mutex_);
    const uint32_t done = completed_buffers_;
    completed_buffers_ = 0;
    return done;
}

std::vector<std::string> N64AudioSystem::take_diag_logs() {
    std::lock_guard<std::mutex> lock(device_mutex_);
    std::vector<std::string> out;
    out.swap(diag_logs_);
    return out;
}

uint32_t N64AudioSystem::seg_resolve(uint32_t addr) const noexcept {
    const uint32_t segment = (addr >> 24) & 0x3Fu;
    const uint32_t offset = addr & 0x00FFFFFFu;
    if (segment >= 16u) {
        return offset & 0x1FFFFFFFu;
    }
    return (seg_base_[segment] + offset) & 0x1FFFFFFFu;
}

void N64AudioSystem::process_audio_alist(uint8_t* rdram, size_t rdram_size,
                                         uint32_t alist_vaddr, uint32_t alist_bytes) {
    if (!rdram || alist_bytes < 8) return;
    const uint32_t list_phys = alist_vaddr & 0x1FFFFFFFu;
    if (list_phys >= rdram_size) return;

    const uint32_t max_bytes = static_cast<uint32_t>(std::min<size_t>(alist_bytes, rdram_size - list_phys));
    seg_base_.fill(0);
    ++audio_task_count_;

    static constexpr uint32_t kDmemMask = static_cast<uint32_t>(kDmemSize - 1u);   // 0x0FFF
    static constexpr uint32_t kDmemMask16 = static_cast<uint32_t>(kDmemSize - 2u); // 0x0FFE

    const auto dmem_rd16 = [&](uint32_t addr) -> int16_t {
        return rd_be16(&dmem_[addr & kDmemMask16]);
    };
    const auto dmem_wr16 = [&](uint32_t addr, int16_t val) {
        wr_be16(&dmem_[addr & kDmemMask16], val);
    };

    uint32_t adpcm_ops = 0, resample_ops = 0, envmix_ops = 0, mixer_ops = 0, interleave_ops = 0;
    uint32_t last_save_dst = 0, last_save_count = 0; int save_ops = 0; int op0_hist[16]{}; uint32_t op_all[128]{};
    const bool dump_cmds = (audio_task_count_ == 1);
    std::ofstream cmd_file;
    if (dump_cmds) cmd_file.open("audio_cmds.log", std::ios::trunc);

    for (uint32_t off = 0; off + 8 <= max_bytes; off += 8) {
        const uint32_t w0 = rd_be32(rdram + list_phys + off);
        const uint32_t w1 = rd_be32(rdram + list_phys + off + 4);
                        const uint8_t op = static_cast<uint8_t>((w0 >> 24) & 0x7Fu);
                if (op < 16) ++op0_hist[op];
                ++op_all[op & 127u];
                if (dump_cmds && cmd_file && off < 8u * 400u) cmd_file << std::format("off={:#06x} op={:#04x} w0={:#010x} w1={:#010x}\n", off, op, w0, w1);

                switch (op) {
            case 0x00: // A_SPNOOP
                break;

            case 0x01: { // A_ADPCM (SGI aspMain ABI1 4-bit VADPCM decoder)
                ++adpcm_ops;
                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                const uint32_t state_phys = seg_resolve(w1);
                const uint32_t aligned_out_bytes = (static_cast<uint32_t>(buf_count_) + 31u) & ~31u;
                uint32_t rem_bytes = aligned_out_bytes;

                int16_t last_frame[16]{};
                if ((flags & 0x01u) == 0) { // !A_INIT: load loop state if A_LOOP, else voice state
                    const uint32_t src_state = (flags & 0x02u) ? loop_phys_ : state_phys;
                    if (src_state + 32 <= rdram_size) {
                        for (int i = 0; i < 16; ++i) {
                            last_frame[i] = rd_be16(rdram + src_state + i * 2);
                        }
                    }
                }

                uint32_t in_pos = buf_in_;
                uint32_t out_pos = buf_out_;

                int16_t init_prefix[16];
                std::memcpy(init_prefix, last_frame, sizeof(init_prefix));

                // Write 16-sample state prefix at dmem[buf_out_], then decode into temp buffer
                // and copy only exact buf_count_ bytes so non-32B-aligned sub-frames never overrun DMEM.
                for (int i = 0; i < 16; ++i) {
                    dmem_wr16(out_pos + static_cast<uint32_t>(i) * 2u, last_frame[i]);
                }
                out_pos += 32u;

                std::array<uint8_t, kDmemSize> decoded_tmp{};
                uint32_t decoded_bytes = 0;

                while (rem_bytes >= 32u) {
                    const uint8_t code = dmem_[in_pos & kDmemMask];
                    ++in_pos;
                    const unsigned scale = (code >> 4) & 0xFu;
                    const unsigned pred = code & 0xFu;
                    const int16_t* const cb_entry = &adpcm_book_[pred << 4];
                    const int16_t* const book1 = cb_entry;
                    const int16_t* const book2 = cb_entry + 8;

                    int32_t frame[16];
                    for (int i = 0; i < 8; ++i) {
                        const uint8_t byte = dmem_[in_pos & kDmemMask];
                        ++in_pos;
                        const int32_t hi_nib = static_cast<int8_t>(byte & 0xF0u) >> 4;
                        const int32_t lo_nib = static_cast<int8_t>((byte & 0x0Fu) << 4) >> 4;
                        frame[i * 2 + 0] = hi_nib << scale;
                        frame[i * 2 + 1] = lo_nib << scale;
                    }

                    auto compute_residuals = [&](int16_t* dst, const int32_t* src,
                                                 const int16_t* last_samples, int count) {
                        const int64_t l1 = last_samples[0];
                        const int64_t l2 = last_samples[1];
                        for (int i = 0; i < count; ++i) {
                            int64_t accu = static_cast<int64_t>(src[i]) << 11;
                            accu += static_cast<int64_t>(book1[i]) * l1;
                            accu += static_cast<int64_t>(book2[i]) * l2;
                            for (int j = 0; j < i; ++j) {
                                accu += static_cast<int64_t>(book2[j]) * static_cast<int64_t>(src[i - 1 - j]);
                            }
                            dst[i] = clamp_s16(accu >> 11);
                        }
                    };

                    compute_residuals(last_frame, frame, last_frame + 14, 8);
                    compute_residuals(last_frame + 8, frame + 8, last_frame + 6, 8);

                    for (int i = 0; i < 16; ++i) {
                        if (decoded_bytes + 2u <= kDmemSize) {
                            wr_be16(&decoded_tmp[decoded_bytes], last_frame[i]);
                            decoded_bytes += 2u;
                        }
                    }
                    rem_bytes -= 32u;
                }

                const uint32_t copy_bytes = std::min<uint32_t>(aligned_out_bytes, decoded_bytes);
                for (uint32_t i = 0; i < copy_bytes; ++i) {
                    dmem_[(out_pos + i) & kDmemMask] = decoded_tmp[i];
                }

                // Persist the exact 16-sample overlap state ending at copy_bytes (combining init_prefix + decoded_tmp)
                if (state_phys + 32 <= rdram_size) {
                    const int32_t exact_samples = static_cast<int32_t>(copy_bytes >> 1u);
                    for (int i = 0; i < 16; ++i) {
                        const int32_t stream_idx = exact_samples - 16 + i;
                        const int16_t s = (stream_idx < 0)
                            ? init_prefix[16 + stream_idx]
                            : rd_be16(&decoded_tmp[static_cast<uint32_t>(stream_idx) * 2u]);
                        wr_be16(rdram + state_phys + i * 2, s);
                    }
                }
                break;
            }

            case 0x02: { // A_CLEARBUFF
                const uint32_t dmem_dst = w0 & 0xFFFFu;
                const uint32_t count = w1 & 0xFFFu;
                if (count == 0) break;
                const uint32_t aligned = (count + 15u) & ~15u;
                for (uint32_t i = 0; i < aligned; ++i) {
                    dmem_[(dmem_dst + i) & kDmemMask] = 0;
                }
                break;
            }

            case 0x03: { // A_ENVMIXER (SGI aspMain ABI1 stereo exponential envelope mixer)
                ++envmix_ops;
                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                const uint32_t state_phys = seg_resolve(w1);
                const bool init = (flags & 0x01u) != 0;
                const bool aux = (flags & 0x08u) != 0;

                uint8_t save_buffer[80]{};
                if (state_phys + sizeof(save_buffer) <= rdram_size) {
                    std::memcpy(save_buffer, rdram + state_phys, sizeof(save_buffer));
                }

                int64_t value[2];
                int64_t step[2];
                int64_t target[2];
                uint32_t exp_rates[2];
                int64_t exp_seq[2];
                int16_t dry;
                int16_t wet;

                if (init) {
                    const int16_t vol[2] = { setvol_l_, setvol_r_ };
                    const int16_t tgt[2] = { settgt_l_, settgt_r_ };
                    const uint32_t rate[2] = { setrate_l_, setrate_r_ };
                    dry = setdry_;
                    wet = setwet_;
                    for (int c = 0; c < 2; ++c) {
                        value[c] = std::clamp<int64_t>(static_cast<int64_t>(vol[c]) << 16, 0ll, 0x7FFF0000ll);
                        target[c] = std::clamp<int64_t>(static_cast<int64_t>(tgt[c]) << 16, 0ll, 0x7FFF0000ll);
                        exp_rates[c] = rate[c];
                        exp_seq[c] = std::clamp<int64_t>(target[c] - value[c], -0x7FFF0000ll, 0x7FFF0000ll);
                    }
                } else {
                    wet = rd_be16(save_buffer + 0);
                    dry = rd_be16(save_buffer + 4);
                    target[0] = std::clamp<int64_t>(static_cast<int32_t>(rd_be32(save_buffer + 8)), 0ll, 0x7FFF0000ll);
                    target[1] = std::clamp<int64_t>(static_cast<int32_t>(rd_be32(save_buffer + 12)), 0ll, 0x7FFF0000ll);
                    exp_rates[0] = rd_be32(save_buffer + 16);
                    exp_rates[1] = rd_be32(save_buffer + 20);
                    for (int c = 0; c < 2; ++c) {
                        exp_seq[c] = std::clamp<int64_t>(static_cast<int32_t>(rd_be32(save_buffer + 24 + c * 4)), -0x7FFF0000ll, 0x7FFF0000ll);
                    }
                    value[0] = std::clamp<int64_t>(static_cast<int32_t>(rd_be32(save_buffer + 32)), 0ll, 0x7FFF0000ll);
                    value[1] = std::clamp<int64_t>(static_cast<int32_t>(rd_be32(save_buffer + 36)), 0ll, 0x7FFF0000ll);
                }

                step[0] = target[0] - value[0];
                step[1] = target[1] - value[1];

                auto ramp_step = [](int64_t& val, int64_t& stp, int64_t tgt) -> int16_t {
                    val = std::clamp<int64_t>(val + stp, 0ll, 0x7FFF0000ll);
                    const bool target_reached = (stp <= 0) ? (val <= tgt) : (val >= tgt);
                    if (target_reached) {
                        val = tgt;
                        stp = 0;
                    }
                    return clamp_s16(val >> 16);
                };

                const size_t nbuf = aux ? 4u : 2u;
                const uint32_t buffers[4] = { env_main_l_, env_main_r_, env_aux_l_, env_aux_r_ };
                const uint32_t total_samples = static_cast<uint32_t>(env_count_) >> 1u;
                uint32_t ptr = 0;

                for (uint32_t y = 0; y < env_count_; y += 16u) {
                    for (int c = 0; c < 2; ++c) {
                        if (step[c] != 0) {
                            if (exp_rates[c] == 0 || exp_rates[c] >= 0x10000u) {
                                step[c] = (target[c] - value[c]) /
                                          std::max<int64_t>(1, static_cast<int64_t>(total_samples - ptr));
                            } else {
                                exp_seq[c] = (exp_seq[c] * static_cast<int64_t>(exp_rates[c])) >> 16;
                                const int64_t desired = target[c] - exp_seq[c];
                                step[c] = (desired - value[c]) >> 3;
                            }
                        }
                    }
                    for (int x = 0; x < 8 && ptr < total_samples; ++x) {
                        const int16_t l_vol = ramp_step(value[0], step[0], target[0]);
                        const int16_t r_vol = ramp_step(value[1], step[1], target[1]);
                        const int16_t gains[4] = {
                            clamp_s16((static_cast<int32_t>(l_vol) * static_cast<int32_t>(dry) + 0x4000) >> 15),
                            clamp_s16((static_cast<int32_t>(r_vol) * static_cast<int32_t>(dry) + 0x4000) >> 15),
                            clamp_s16((static_cast<int32_t>(l_vol) * static_cast<int32_t>(wet) + 0x4000) >> 15),
                            clamp_s16((static_cast<int32_t>(r_vol) * static_cast<int32_t>(wet) + 0x4000) >> 15)
                        };
                        const int32_t src = static_cast<int32_t>(dmem_rd16(env_in_ + ptr * 2u));
                        for (size_t b = 0; b < nbuf; ++b) {
                            const uint32_t daddr = buffers[b] + ptr * 2u;
                            const int32_t mixed = static_cast<int32_t>(dmem_rd16(daddr)) +
                                                  ((src * static_cast<int32_t>(gains[b])) >> 15);
                            dmem_wr16(daddr, clamp_s16(mixed));
                        }
                        ++ptr;
                    }
                }

                wr_be16(save_buffer + 0, wet);
                wr_be16(save_buffer + 4, dry);
                wr_be32(save_buffer + 8, static_cast<uint32_t>(static_cast<int32_t>(target[0])));
                wr_be32(save_buffer + 12, static_cast<uint32_t>(static_cast<int32_t>(target[1])));
                wr_be32(save_buffer + 16, exp_rates[0]);
                wr_be32(save_buffer + 20, exp_rates[1]);
                wr_be32(save_buffer + 24, static_cast<uint32_t>(static_cast<int32_t>(exp_seq[0])));
                wr_be32(save_buffer + 28, static_cast<uint32_t>(static_cast<int32_t>(exp_seq[1])));
                wr_be32(save_buffer + 32, static_cast<uint32_t>(static_cast<int32_t>(value[0])));
                wr_be32(save_buffer + 36, static_cast<uint32_t>(static_cast<int32_t>(value[1])));
                if (state_phys + sizeof(save_buffer) <= rdram_size) {
                    std::memcpy(rdram + state_phys, save_buffer, sizeof(save_buffer));
                }
                break;
            }

            case 0x04: { // A_LOADBUFF
                if (buf_count_ == 0) break;
                const uint32_t dmem_dst = static_cast<uint32_t>(buf_in_) & ~3u;
                const uint32_t dram_src = seg_resolve(w1) & ~7u;
                const uint32_t count = (static_cast<uint32_t>(buf_count_) + 7u) & ~7u;
                if (dram_src < rdram_size) {
                    const uint32_t safe_len = static_cast<uint32_t>(std::min<size_t>(count, rdram_size - dram_src));
                    int lnz = 0; int16_t lpeak = 0;
                    for (uint32_t i = 0; i < safe_len; ++i) {
                        const uint8_t b = rdram[dram_src + i];
                        if (b != 0) ++lnz;
                        dmem_[(dmem_dst + i) & kDmemMask] = b;
                    }
                    if (dump_cmds && cmd_file && dram_src + 1 < rdram_size) {
                        for (uint32_t i = 0; i + 1 < safe_len; i += 2) { const int16_t v = rd_be16(rdram + dram_src + i); if (v > lpeak) lpeak = v; else if (-int32_t(v) > lpeak) lpeak = -int32_t(v); }
                        cmd_file << std::format("  LOADBUFF src={:#010x} dst={:#x} len={} nzbytes={} peak={}\n", dram_src, dmem_dst, safe_len, lnz, lpeak);
                    }
                }
                break;
            }

            case 0x05: { // A_RESAMPLE (16.16 fixed-point phase accumulation with authentic 4-tap Kaiser sinc LUT)
                ++resample_ops;
                static constexpr int16_t kResampleLut[64 * 4] = {
                    0x0c39, 0x66ad, 0x0d46, 0xffdf, 0x0b39, 0x6696, 0x0e5f, 0xffd8,
                    0x0a44, 0x6669, 0x0f83, 0xffd0, 0x095a, 0x6626, 0x10b4, 0xffc8,
                    0x087d, 0x65cd, 0x11f0, 0xffbf, 0x07ab, 0x655e, 0x1338, 0xffb6,
                    0x06e4, 0x64d9, 0x148c, 0xffac, 0x0628, 0x643f, 0x15eb, 0xffa1,
                    0x0577, 0x638f, 0x1756, 0xff96, 0x04d1, 0x62cb, 0x18cb, 0xff8a,
                    0x0435, 0x61f3, 0x1a4c, 0xff7e, 0x03a4, 0x6106, 0x1bd7, 0xff71,
                    0x031c, 0x6007, 0x1d6c, 0xff64, 0x029f, 0x5ef5, 0x1f0b, 0xff56,
                    0x022a, 0x5dd0, 0x20b3, 0xff48, 0x01be, 0x5c9a, 0x2264, 0xff3a,
                    0x015b, 0x5b53, 0x241e, 0xff2c, 0x0101, 0x59fc, 0x25e0, 0xff1e,
                    0x00ae, 0x5896, 0x27a9, 0xff10, 0x0063, 0x5720, 0x297a, 0xff02,
                    0x001f, 0x559d, 0x2b50, 0xfef4, 0xffe2, 0x540d, 0x2d2c, 0xfee8,
                    0xffac, 0x5270, 0x2f0d, 0xfedb, 0xff7c, 0x50c7, 0x30f3, 0xfed0,
                    0xff53, 0x4f14, 0x32dc, 0xfec6, 0xff2e, 0x4d57, 0x34c8, 0xfebd,
                    0xff0f, 0x4b91, 0x36b6, 0xfeb6, 0xfef5, 0x49c2, 0x38a5, 0xfeb0,
                    0xfedf, 0x47ed, 0x3a95, 0xfeac, 0xfece, 0x4611, 0x3c85, 0xfeab,
                    0xfec0, 0x4430, 0x3e74, 0xfeac, 0xfeb6, 0x424a, 0x4060, 0xfeaf,
                    0xfeaf, 0x4060, 0x424a, 0xfeb6, 0xfeac, 0x3e74, 0x4430, 0xfec0,
                    0xfeab, 0x3c85, 0x4611, 0xfece, 0xfeac, 0x3a95, 0x47ed, 0xfedf,
                    0xfeb0, 0x38a5, 0x49c2, 0xfef5, 0xfeb6, 0x36b6, 0x4b91, 0xff0f,
                    0xfebd, 0x34c8, 0x4d57, 0xff2e, 0xfec6, 0x32dc, 0x4f14, 0xff53,
                    0xfed0, 0x30f3, 0x50c7, 0xff7c, 0xfedb, 0x2f0d, 0x5270, 0xffac,
                    0xfee8, 0x2d2c, 0x540d, 0xffe2, 0xfef4, 0x2b50, 0x559d, 0x001f,
                    0xff02, 0x297a, 0x5720, 0x0063, 0xff10, 0x27a9, 0x5896, 0x00ae,
                    0xff1e, 0x25e0, 0x59fc, 0x0101, 0xff2c, 0x241e, 0x5b53, 0x015b,
                    0xff3a, 0x2264, 0x5c9a, 0x01be, 0xff48, 0x20b3, 0x5dd0, 0x022a,
                    0xff56, 0x1f0b, 0x5ef5, 0x029f, 0xff64, 0x1d6c, 0x6007, 0x031c,
                    0xff71, 0x1bd7, 0x6106, 0x03a4, 0xff7e, 0x1a4c, 0x61f3, 0x0435,
                    0xff8a, 0x18cb, 0x62cb, 0x04d1, 0xff96, 0x1756, 0x638f, 0x0577,
                    0xffa1, 0x15eb, 0x643f, 0x0628, 0xffac, 0x148c, 0x64d9, 0x06e4,
                    0xffb6, 0x1338, 0x655e, 0x07ab, 0xffbf, 0x11f0, 0x65cd, 0x087d,
                    0xffc8, 0x10b4, 0x6626, 0x095a, 0xffd0, 0x0f83, 0x6669, 0x0a44,
                    0xffd8, 0x0e5f, 0x6696, 0x0b39, 0xffdf, 0x0d46, 0x66ad, 0x0c39
                };

                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                const uint32_t pitch = (w0 & 0xFFFFu) << 1; // Q16.16
                const uint32_t state_phys = seg_resolve(w1);
                const uint32_t aligned_bytes = (static_cast<uint32_t>(buf_count_) + 15u) & ~15u;
                const uint32_t out_samples = std::min<uint32_t>(aligned_bytes >> 1u, static_cast<uint32_t>(kDmemSize / 2u));

                constexpr uint32_t kDmemSamples = static_cast<uint32_t>(kDmemSize / 2u);
                auto sample_at = [&](int32_t pos) -> int16_t {
                    const uint32_t wrapped = static_cast<uint32_t>(pos) & (kDmemSamples - 1u);
                    return dmem_rd16(wrapped * 2u);
                };
                auto store_sample = [&](int32_t pos, int16_t val) {
                    const uint32_t wrapped = static_cast<uint32_t>(pos) & (kDmemSamples - 1u);
                    dmem_wr16(wrapped * 2u, val);
                };

                // aspMain places the 4-sample resample history immediately before buf_in_.
                int32_t ipos = static_cast<int32_t>(static_cast<uint32_t>(buf_in_) >> 1u) - 4;
                uint32_t pitch_accu = 0;
                if ((flags & 0x01u) != 0) { // A_INIT: reset history and phase
                    for (int k = 0; k < 4; ++k) store_sample(ipos + k, 0);
                } else if (state_phys + 10 <= rdram_size) { // A_CONTINUE: restore history and phase
                    for (int k = 0; k < 4; ++k) store_sample(ipos + k, rd_be16(rdram + state_phys + static_cast<uint32_t>(k) * 2u));
                    pitch_accu = static_cast<uint16_t>(rd_be16(rdram + state_phys + 8u));
                }

                // Write resampled output to a temporary stack buffer first so overlapping buf_in_/buf_out_ never clobber input.
                std::array<int16_t, kDmemSize / 2u> temp_out{};
                for (uint32_t n = 0; n < out_samples; ++n) {
                    const int16_t* const lut = &kResampleLut[((pitch_accu & 0xFC00u) >> 8u)];
                    int32_t v = static_cast<int32_t>(sample_at(ipos)) * lut[0];
                    v += static_cast<int32_t>(sample_at(ipos + 1)) * lut[1];
                    v += static_cast<int32_t>(sample_at(ipos + 2)) * lut[2];
                    v += static_cast<int32_t>(sample_at(ipos + 3)) * lut[3];
                    temp_out[n] = clamp_s16(v >> 15);

                    pitch_accu += pitch;
                    ipos += static_cast<int32_t>(pitch_accu >> 16);
                    pitch_accu &= 0xFFFFu;
                }

                for (uint32_t n = 0; n < out_samples; ++n) {
                    dmem_wr16(static_cast<uint32_t>(buf_out_) + n * 2u, temp_out[n]);
                }

                // Persist the 4-sample history and fractional phase to state_phys
                if (state_phys + 10 <= rdram_size) {
                    for (int k = 0; k < 4; ++k) {
                        wr_be16(rdram + state_phys + static_cast<uint32_t>(k) * 2u, sample_at(ipos + k));
                    }
                    wr_be16(rdram + state_phys + 8u, static_cast<int16_t>(static_cast<uint16_t>(pitch_accu)));
                }
                break;
            }

            case 0x06: { // A_SAVEBUFF
                if (buf_count_ == 0) break;
                const uint32_t dmem_src = static_cast<uint32_t>(buf_out_) & ~3u;
                const uint32_t dram_dst = seg_resolve(w1) & ~7u;
                const uint32_t count = (static_cast<uint32_t>(buf_count_) + 7u) & ~7u;
                ++save_ops; last_save_dst = dram_dst; last_save_count = count;
                if (dram_dst < rdram_size) {
                    const uint32_t safe_len = static_cast<uint32_t>(std::min<size_t>(count, rdram_size - dram_dst));
                    for (uint32_t i = 0; i < safe_len; ++i) {
                        rdram[dram_dst + i] = dmem_[(dmem_src + i) & kDmemMask];
                    }
                }
                break;
            }

            case 0x07: { // A_SEGMENT
                const uint32_t seg = (w1 >> 24) & 0x3Fu;
                if (seg < 16u) {
                    seg_base_[seg] = w1 & 0x00FFFFFFu;
                }
                break;
            }

            case 0x08: { // A_SETBUFF
                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                if (flags & 0x08u) { // A_AUX
                    env_main_r_ = static_cast<uint16_t>(w0 & 0xFFFFu);
                    env_aux_l_  = static_cast<uint16_t>((w1 >> 16) & 0xFFFFu);
                    env_aux_r_  = static_cast<uint16_t>(w1 & 0xFFFFu);
                } else {
                    buf_in_     = static_cast<uint16_t>(w0 & 0xFFFFu);
                    buf_out_    = static_cast<uint16_t>((w1 >> 16) & 0xFFFFu);
                    buf_count_  = static_cast<uint16_t>(w1 & 0xFFFFu);
                    env_in_     = buf_in_;
                    env_main_l_ = buf_out_;
                    env_count_  = buf_count_;
                }
                break;
            }

            case 0x09: { // A_SETVOL
                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                const int16_t v = static_cast<int16_t>(w0 & 0xFFFFu);
                if (flags & 0x08u) { // A_AUX: dry / wet gains
                    setdry_ = v;
                    setwet_ = static_cast<int16_t>(w1 & 0xFFFFu);
                } else if (flags & 0x04u) { // A_VOL: initial current volume
                    if (flags & 0x02u) setvol_l_ = v; // A_LEFT
                    else               setvol_r_ = v; // A_RIGHT
                } else { // Target volume + 16.16 exponential rate
                    if (flags & 0x02u) {
                        settgt_l_ = v;
                        setrate_l_ = w1;
                    } else {
                        settgt_r_ = v;
                        setrate_r_ = w1;
                    }
                }
                break;
            }

            case 0x0A: { // A_DMEMMOVE
                const uint32_t src = w0 & 0xFFFFu;
                const uint32_t dst = (w1 >> 16) & 0xFFFFu;
                const uint32_t count = w1 & 0xFFFFu;
                if (count == 0) break;
                const uint32_t aligned = (count + 15u) & ~15u;
                for (uint32_t i = 0; i < aligned; ++i) {
                    dmem_[(dst + i) & kDmemMask] = dmem_[(src + i) & kDmemMask];
                }
                break;
            }

            case 0x0B: { // A_LOADADPCM
                const uint32_t count_bytes = (static_cast<uint32_t>(w0 & 0xFFFFu) + 7u) & ~7u;
                const uint32_t dram_src = seg_resolve(w1);
                const size_t nshorts = std::min<size_t>(count_bytes >> 1, adpcm_book_.size());
                if (dram_src < rdram_size && nshorts * 2u <= rdram_size - dram_src) {
                    for (size_t i = 0; i < nshorts; ++i) {
                        adpcm_book_[i] = rd_be16(rdram + dram_src + i * 2);
                    }
                }
                adpcm_book_entries_ = std::max<uint32_t>(1u, static_cast<uint32_t>(nshorts / 16u));
                break;
            }

            case 0x0C: { // A_MIXER
                ++mixer_ops;
                if (buf_count_ == 0) break;
                const int32_t gain = static_cast<int16_t>(w0 & 0xFFFFu);
                const uint32_t dmem_in = (w1 >> 16) & 0xFFFFu;
                const uint32_t dmem_out = w1 & 0xFFFFu;
                const uint32_t aligned = (static_cast<uint32_t>(buf_count_) + 31u) & ~31u;
                const uint32_t nsamples = aligned >> 1u;
                for (uint32_t i = 0; i < nsamples; ++i) {
                    const int32_t s = dmem_rd16(dmem_in + i * 2u);
                    const int32_t acc = static_cast<int32_t>(dmem_rd16(dmem_out + i * 2u)) + ((s * gain) >> 15);
                    dmem_wr16(dmem_out + i * 2u, clamp_s16(acc));
                }
                break;
            }

            case 0x0D: { // A_INTERLEAVE
                ++interleave_ops;
                if (buf_count_ == 0) break;
                const uint32_t left_dmem = (w1 >> 16) & 0xFFFFu;
                const uint32_t right_dmem = w1 & 0xFFFFu;
                const uint32_t aligned = (static_cast<uint32_t>(buf_count_) + 15u) & ~15u;
                const uint32_t nframes = aligned >> 1u;
                std::array<int16_t, kDmemSize / 2> interleaved;
                const uint32_t safe_frames = std::min<uint32_t>(nframes, static_cast<uint32_t>(kDmemSize / 4u));
                for (uint32_t i = 0; i < safe_frames; ++i) {
                    interleaved[i * 2u + 0u] = dmem_rd16(left_dmem + i * 2u);
                    interleaved[i * 2u + 1u] = dmem_rd16(right_dmem + i * 2u);
                }
                for (uint32_t i = 0; i < safe_frames * 2u; ++i) {
                    dmem_wr16(buf_out_ + i * 2u, interleaved[i]);
                }
                break;
            }

            case 0x0E: { // A_POLEF (SGI aspMain 8-sample vector pole filter)
                if (buf_count_ == 0) break;
                const uint8_t flags = static_cast<uint8_t>((w0 >> 16) & 0xFFu);
                const int32_t gain = static_cast<int16_t>(w0 & 0xFFFFu);
                const uint32_t state_phys = seg_resolve(w1);
                const uint32_t count = (static_cast<uint32_t>(buf_count_) + 15u) & ~15u;

                const int16_t* const h1 = &adpcm_book_[0];
                const int16_t* const h2 = &adpcm_book_[8];
                int16_t h2_before[8];
                int16_t h2_scaled[8];
                for (int i = 0; i < 8; ++i) {
                    h2_before[i] = h2[i];
                    h2_scaled[i] = static_cast<int16_t>((static_cast<int32_t>(h2[i]) * gain) >> 14);
                }

                int16_t l1 = 0;
                int16_t l2 = 0;
                if ((flags & 0x01u) == 0 && state_phys + 8 <= rdram_size) {
                    l1 = rd_be16(rdram + state_phys + 4u);
                    l2 = rd_be16(rdram + state_phys + 6u);
                }

                uint32_t in_pos = buf_in_;
                uint32_t out_pos = buf_out_;
                int16_t out[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
                uint32_t remaining = count;
                do {
                    int16_t frame[8];
                    for (int i = 0; i < 8; ++i) {
                        frame[i] = dmem_rd16(in_pos + static_cast<uint32_t>(i) * 2u);
                    }
                    in_pos += 16u;
                    for (int i = 0; i < 8; ++i) {
                        int32_t accu = static_cast<int32_t>(frame[i]) * gain;
                        accu += static_cast<int32_t>(h1[i]) * static_cast<int32_t>(l1);
                        accu += static_cast<int32_t>(h2_before[i]) * static_cast<int32_t>(l2);
                        for (int k = 0; k < i; ++k) {
                            accu += static_cast<int32_t>(h2_scaled[k]) * static_cast<int32_t>(frame[i - 1 - k]);
                        }
                        out[i] = clamp_s16(accu >> 14);
                    }
                    for (int i = 0; i < 8; ++i) {
                        dmem_wr16(out_pos + static_cast<uint32_t>(i) * 2u, out[i]);
                    }
                    out_pos += 16u;
                    l1 = out[6];
                    l2 = out[7];
                    remaining -= 16u;
                } while (remaining != 0);

                if (state_phys + 8 <= rdram_size) {
                    for (int i = 0; i < 4; ++i) {
                        wr_be16(rdram + state_phys + static_cast<uint32_t>(i) * 2u, out[4 + i]);
                    }
                }
                break;
            }

            case 0x0F: { // A_SETLOOP
                loop_phys_ = seg_resolve(w1);
                break;
            }

            case 0x10: { // A_HILOGAIN (ABI2/n_aspMain high/low gain multiplier)
                const int32_t gain = static_cast<int8_t>((w0 >> 16) & 0xFFu);
                const uint32_t count = (w0 & 0xFFFFu);
                const uint32_t dmem_addr = (w1 >> 16) & 0xFFFFu;
                const uint32_t nsamples = count >> 1;
                for (uint32_t i = 0; i < nsamples; ++i) {
                    const int32_t s = dmem_rd16(dmem_addr + i * 2u);
                    dmem_wr16(dmem_addr + i * 2u, clamp_s16((s * gain) >> 4));
                }
                break;
            }

            default:
                break;
        }
    }

    {
        static int task_dbg = 0;
        if (task_dbg++ < 4 || (audio_task_count_ % 300) == 0) {
            int nz = 0; int32_t peak = 0;
            for (uint32_t i = 0; i + 1 < last_save_count && last_save_dst + i + 1 < rdram_size; i += 2) {
                const int16_t v = rd_be16(rdram + last_save_dst + i);
                if (v != 0) ++nz;
                if (v > peak) peak = v; else if (-int32_t(v) > peak) peak = -int32_t(v);
            }
            std::ofstream ad("audio_diag.log", std::ios::app);
            if (ad && task_dbg <= 2) {
                ad << "  DMEM:";
                for (uint32_t blk : {0x000u, 0x140u, 0x280u, 0x440u, 0x580u, 0x6c0u, 0x800u, 0x940u}) {
                    int bnz = 0; int16_t bpk = 0;
                    for (uint32_t i = 0; i + 1 < 0x140u; i += 2) { const int16_t v = rd_be16(&dmem_[(blk + i) & kDmemMask]); if (v != 0) ++bnz; if (v > bpk) bpk = v; else if (-int32_t(v) > bpk) bpk = -int32_t(v); }
                    ad << std::format(" {:#x}:nz={},pk={}", blk, bnz, bpk);
                }
                ad << "\n";
            }
            std::string all_hist;
            for (int i = 0; i < 128; ++i) if (op_all[i]) all_hist += std::format("{}:{}({}) ", i, op_all[i], (char)(i < 32 ? (i < 16 ? 'a' + i : 'A' + i - 16) : '?'));
            if (ad) ad << std::format("  ALLOPS {}\n", all_hist);
            if (ad) ad << std::format("[TASK] n={} bytes={} hist=[{}] saves={} save_dst={:#010x} cnt={} nz={} peak={} buf_in={:#x} buf_out={:#x} count={:#x} vol=({},{}) tgt=({},{}) dry={} wet={}\n",
                audio_task_count_, alist_bytes, std::format("{} {} {} {} {} {} {} {} {} {} {} {} {} {} {} {}", op0_hist[0],op0_hist[1],op0_hist[2],op0_hist[3],op0_hist[4],op0_hist[5],op0_hist[6],op0_hist[7],op0_hist[8],op0_hist[9],op0_hist[10],op0_hist[11],op0_hist[12],op0_hist[13],op0_hist[14],op0_hist[15]),
                save_ops, last_save_dst, last_save_count, nz, peak, buf_in_, buf_out_, buf_count_, setvol_l_, setvol_r_, settgt_l_, settgt_r_, setdry_, setwet_);
        }
    }
    (void)adpcm_ops; (void)resample_ops; (void)envmix_ops; (void)mixer_ops; (void)interleave_ops;
}

} // namespace n64_rt
