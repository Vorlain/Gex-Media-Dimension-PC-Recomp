#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

namespace n64_rt {

struct StagedWavTrack {
    std::string name;
    uint32_t sample_rate = 22050;
    std::vector<int16_t> interleaved_pcm;
    size_t play_cursor = 0;
};

class AudioHub {
public:
    void activate_for_cart(const std::string& cart_code, uint32_t sample_rate = 22050, const std::filesystem::path& base_dir = ".");
    void record_output_pcm(const int16_t* interleaved_stereo, size_t stereo_frames, uint32_t sample_rate);
    void capture_adpcm_sample(uint32_t source_crc, const int16_t* mono_pcm, size_t sample_count, uint32_t sample_rate);
    bool mix_staged_audio(int16_t* interleaved_stereo, size_t stereo_frames);
    void flush_capture_wav();

    size_t staged_count() const noexcept { return staged_tracks_.size(); }
    const std::filesystem::path& audio_dir() const noexcept { return audio_dir_; }

private:
    void load_staged_manifest();
    static bool load_wav_file(const std::filesystem::path& path, StagedWavTrack& out_track);
    static void write_wav_file(const std::filesystem::path& path, const int16_t* pcm, size_t total_samples, uint16_t channels, uint32_t sample_rate);

    std::string cart_code_;
    std::filesystem::path audio_dir_;
    uint32_t capture_rate_ = 22050;
    std::vector<int16_t> capture_ring_;
    bool capture_flushed_ = false;
    std::unordered_map<uint32_t, bool> captured_sample_crcs_;
    std::unordered_map<uint32_t, StagedWavTrack> staged_tracks_;
};

} // namespace n64_rt