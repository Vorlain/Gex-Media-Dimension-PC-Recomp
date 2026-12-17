#pragma once
#include "n64_runtime/audio_hub.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace n64_rt {

class N64AudioSystem {
public:
    N64AudioSystem();
    ~N64AudioSystem();

    N64AudioSystem(const N64AudioSystem&) = delete;
    N64AudioSystem& operator=(const N64AudioSystem&) = delete;

    // libultra AI HLE & MMIO interface
    uint32_t set_frequency(uint32_t target_hz);
    void set_dacrate(uint32_t dacrate_reg);
    void set_bitrate(uint32_t bitrate_reg) noexcept { bitrate_ = bitrate_reg & 0xFu; }
    void set_control(uint32_t ctrl_reg) noexcept { dma_enabled_ = (ctrl_reg & 1u) != 0; }
    void set_dram_addr(uint32_t phys_addr) noexcept { pending_dram_addr_ = phys_addr & 0x00FFFFF8u; }

    // Queue big-endian 16-bit stereo PCM buffer from RDRAM into Win32 waveOut ring queue
    int32_t enqueue_next_buffer(const uint8_t* rdram, size_t rdram_size, uint32_t addr_vaddr_or_phys, uint32_t len_bytes);
    void push_ai_dma(const uint8_t* rdram, size_t rdram_size, uint32_t len_bytes) {
        enqueue_next_buffer(rdram, rdram_size, pending_dram_addr_, len_bytes);
    }

    uint32_t get_remaining_bytes();
    uint32_t get_status();
    uint32_t poll_completed_buffers();

    // RSP M_AUDTASK (OSTask type == 2) SGI Audio ABI1 / n_aspMain command list processor
    void process_audio_alist(uint8_t* rdram, size_t rdram_size, uint32_t alist_vaddr, uint32_t alist_bytes);

    // Pop any pending one-time audio diagnostic log lines
    std::vector<std::string> take_diag_logs();
    AudioHub& hub() noexcept { return audio_hub_; }
    const AudioHub& hub() const noexcept { return audio_hub_; }

    [[nodiscard]] uint32_t sample_rate() const noexcept { return sample_rate_; }
    [[nodiscard]] uint64_t audio_task_count() const noexcept { return audio_task_count_; }

private:
    AudioHub audio_hub_;
    static constexpr uint32_t kN64ViNTSCClock = 48681812u;
    static constexpr size_t kDmemSize = 0x1000;            // 4 KB simulated RSP DMEM
    static constexpr size_t kWaveBlockCount = 8;           // 8 fixed WAVEHDR blocks driven by WOM_DONE callback
    static constexpr size_t kWaveBlockFrames = 256;        // 256 stereo frames per block (~11.6 ms @ 22050 Hz -> >60 Hz AI cadence)
    static constexpr size_t kWaveBlockBytes = kWaveBlockFrames * 4; // 1024 bytes per WAVEHDR block
    static constexpr size_t kRingCapacityFrames = 32768;   // Continuous circular sample ring (~1.48 s @ 22050 Hz)

    struct StereoFrame {
        int16_t l;
        int16_t r;
    };

    static uint32_t normalize_waveout_rate(uint32_t hz) noexcept;
    bool ensure_waveout_open(uint32_t target_hw_rate);
    void close_waveout();
    void on_wave_block_done(void* hwo_ptr, void* hdr_ptr);
    uint32_t seg_resolve(uint32_t addr) const noexcept;

    struct WaveSlot;
    struct WaveOutCallback;

    std::mutex device_mutex_;   // Protects waveOut device open/close and diag_logs_
    std::mutex ring_mutex_;     // Lightweight mutex protecting ring_samples_ and stream state
    void* hwaveout_ = nullptr;  // HWAVEOUT
    uint32_t opened_rate_ = 0;
    uint32_t sample_rate_ = 22050;
    uint32_t bitrate_ = 15;
    bool dma_enabled_ = true;
    uint32_t pending_dram_addr_ = 0;
    bool timer_period_active_ = false;
    std::atomic<bool> closing_{false};
    std::atomic<int> active_callbacks_{0};

    std::vector<WaveSlot> wave_slots_;

    // Continuous circular stereo sample ring decoupled from waveOut block boundaries
    std::array<StereoFrame, kRingCapacityFrames> ring_samples_{};
    size_t ring_read_ = 0;
    size_t ring_write_ = 0;
    size_t ring_count_ = 0;
    int16_t last_out_l_ = 0;
    int16_t last_out_r_ = 0;

    // Byte-accurate OS_EVENT_AI completion pacing queue (one entry per osAiSetNextBuffer submission)
    std::deque<uint32_t> pending_ai_buf_sizes_;
    uint32_t completed_buffers_ = 0;

    // Continuous 1-pole DC-offset blocker state (never reset on underrun)
    float dc_in_l_ = 0.0f;
    float dc_in_r_ = 0.0f;
    float dc_out_l_ = 0.0f;
    float dc_out_r_ = 0.0f;

    // Simulated 4 KB RSP Audio DMEM & 16-entry segment table
    std::array<uint8_t, kDmemSize> dmem_{};
    std::array<uint32_t, 16> seg_base_{};
    std::array<int16_t, 16 * 16> adpcm_book_{}; // up to 16 predictors x (2x8) int16 coefs
    uint32_t adpcm_book_entries_ = 1;
    uint32_t loop_phys_ = 0;

    // Latched A_SETBUFF parameters
    uint16_t buf_in_ = 0;
    uint16_t buf_out_ = 0;
    uint16_t buf_count_ = 0;
    uint16_t env_in_ = 0;
    uint16_t env_main_l_ = 0;
    uint16_t env_main_r_ = 0;
    uint16_t env_aux_l_ = 0;
    uint16_t env_aux_r_ = 0;
    uint16_t env_count_ = 0;

    // Latched A_SETVOL parameters
    int16_t setvol_l_ = 0;
    int16_t setvol_r_ = 0;
    int16_t settgt_l_ = 0;
    int16_t settgt_r_ = 0;
    uint32_t setrate_l_ = 0x00010000u;
    uint32_t setrate_r_ = 0x00010000u;
    int16_t setdry_ = 0x7FFF;
    int16_t setwet_ = 0;

    uint64_t audio_task_count_ = 0;
    uint64_t waveout_buffers_queued_ = 0;
    uint64_t underrun_count_ = 0;
    uint64_t overflow_trim_count_ = 0;
    bool logged_abi_summary_ = false;
    bool logged_waveout_open_ = false;
    std::vector<std::string> diag_logs_;
};

} // namespace n64_rt
