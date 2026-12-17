#include "n64_runtime/audio_hub.hpp"
#include <algorithm>
#include <cstring>
#include <format>
#include <fstream>
#include <sstream>

namespace n64_rt {

void AudioHub::activate_for_cart(const std::string& cart_code, uint32_t sample_rate, const std::filesystem::path& base_dir) {
    flush_capture_wav();
    staged_tracks_.clear();
    captured_sample_crcs_.clear();
    capture_ring_.clear();
    capture_flushed_ = false;
    cart_code_ = cart_code;
    capture_rate_ = sample_rate ? sample_rate : 22050u;
    audio_dir_ = base_dir / "audio" / cart_code_;
    std::error_code ec;
    std::filesystem::create_directories(audio_dir_ / "samples", ec);
    load_staged_manifest();
}

void AudioHub::load_staged_manifest() {
    const auto manifest = audio_dir_ / "audio.txt";
    std::ifstream in(manifest);
    if (!in.is_open()) {
        std::ofstream template_out(manifest);
        if (template_out.is_open()) {
            template_out << "# AudioHub Staged WAV Manifest for " << cart_code_ << "\n"
                         << "# Format: <id_hex_or_int> <filename.wav>\n";
        }
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        const size_t c = line.find_first_of("#;");
        if (c != std::string::npos) line.erase(c);
        std::istringstream iss(line);
        std::string id_str, wav_name;
        if (!(iss >> id_str >> wav_name)) continue;
        try {
            const uint32_t id = static_cast<uint32_t>(std::stoul(id_str, nullptr, 0));
            StagedWavTrack track;
            track.name = wav_name;
            if (load_wav_file(audio_dir_ / wav_name, track)) {
                staged_tracks_[id] = std::move(track);
            }
        } catch (...) {}
    }
}

bool AudioHub::load_wav_file(const std::filesystem::path& path, StagedWavTrack& out_track) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f.is_open()) return false;
    const size_t sz = static_cast<size_t>(f.tellg());
    if (sz < 44) return false;
    std::vector<uint8_t> raw(sz);
    f.seekg(0, std::ios::beg);
    f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(sz));
    if (std::memcmp(raw.data(), "RIFF", 4) != 0 || std::memcmp(raw.data() + 8, "WAVE", 4) != 0) return false;

    uint16_t channels = 2;
    uint32_t rate = 22050;
    size_t pos = 12;
    while (pos + 8 <= sz) {
        uint32_t chunk_sz = 0;
        std::memcpy(&chunk_sz, raw.data() + pos + 4, 4);
        if (std::memcmp(raw.data() + pos, "fmt ", 4) == 0 && pos + 24 <= sz) {
            std::memcpy(&channels, raw.data() + pos + 10, 2);
            std::memcpy(&rate, raw.data() + pos + 12, 4);
        } else if (std::memcmp(raw.data() + pos, "data", 4) == 0 && pos + 8 + chunk_sz <= sz) {
            out_track.sample_rate = rate;
            const size_t samples = chunk_sz / 2;
            const int16_t* src = reinterpret_cast<const int16_t*>(raw.data() + pos + 8);
            if (channels == 2) {
                out_track.interleaved_pcm.assign(src, src + samples);
            } else {
                out_track.interleaved_pcm.resize(samples * 2);
                for (size_t i = 0; i < samples; ++i) {
                    out_track.interleaved_pcm[i * 2 + 0] = src[i];
                    out_track.interleaved_pcm[i * 2 + 1] = src[i];
                }
            }
            return !out_track.interleaved_pcm.empty();
        }
        pos += 8 + ((chunk_sz + 1u) & ~1u);
    }
    return false;
}

void AudioHub::write_wav_file(const std::filesystem::path& path, const int16_t* pcm, size_t total_samples, uint16_t channels, uint32_t sample_rate) {
    if (!pcm || total_samples == 0) return;
    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) return;
    const uint32_t data_bytes = static_cast<uint32_t>(total_samples * sizeof(int16_t));
    const uint32_t riff_size = 36u + data_bytes;
    const uint16_t audio_fmt = 1;
    const uint32_t fmt_size = 16;
    const uint32_t byte_rate = sample_rate * channels * 2u;
    const uint16_t block_align = channels * 2u;
    const uint16_t bits_per_sample = 16;

    out.write("RIFF", 4);
    out.write(reinterpret_cast<const char*>(&riff_size), 4);
    out.write("WAVEfmt ", 8);
    out.write(reinterpret_cast<const char*>(&fmt_size), 4);
    out.write(reinterpret_cast<const char*>(&audio_fmt), 2);
    out.write(reinterpret_cast<const char*>(&channels), 2);
    out.write(reinterpret_cast<const char*>(&sample_rate), 4);
    out.write(reinterpret_cast<const char*>(&byte_rate), 4);
    out.write(reinterpret_cast<const char*>(&block_align), 2);
    out.write(reinterpret_cast<const char*>(&bits_per_sample), 2);
    out.write("data", 4);
    out.write(reinterpret_cast<const char*>(&data_bytes), 4);
    out.write(reinterpret_cast<const char*>(pcm), static_cast<std::streamsize>(data_bytes));
}

void AudioHub::record_output_pcm(const int16_t* interleaved_stereo, size_t stereo_frames, uint32_t sample_rate) {
    if (capture_flushed_ || !interleaved_stereo || stereo_frames == 0) return;
    capture_rate_ = sample_rate ? sample_rate : 22050u;
    const size_t max_samples = static_cast<size_t>(capture_rate_) * 2u * 5u;
    const size_t add_samples = stereo_frames * 2u;
    if (capture_ring_.size() + add_samples <= max_samples) {
        capture_ring_.insert(capture_ring_.end(), interleaved_stereo, interleaved_stereo + add_samples);
    }
    if (capture_ring_.size() >= max_samples) {
        flush_capture_wav();
    }
}

void AudioHub::capture_adpcm_sample(uint32_t source_crc, const int16_t* mono_pcm, size_t sample_count, uint32_t sample_rate) {
    if (!mono_pcm || sample_count < 64 || captured_sample_crcs_.contains(source_crc) || captured_sample_crcs_.size() >= 64) return;
    captured_sample_crcs_[source_crc] = true;
    const auto fname = std::format("sample_{:08x}.wav", source_crc);
    write_wav_file(audio_dir_ / "samples" / fname, mono_pcm, sample_count, 1, sample_rate ? sample_rate : 22050u);
}

bool AudioHub::mix_staged_audio(int16_t* interleaved_stereo, size_t stereo_frames) {
    if (staged_tracks_.empty() || !interleaved_stereo || stereo_frames == 0) return false;
    bool mixed = false;
    for (auto& [id, track] : staged_tracks_) {
        if (track.interleaved_pcm.empty()) continue;
        for (size_t i = 0; i < stereo_frames; ++i) {
            if (track.play_cursor + 1 >= track.interleaved_pcm.size()) track.play_cursor = 0;
            const int32_t l = int32_t(interleaved_stereo[i * 2 + 0]) + int32_t(track.interleaved_pcm[track.play_cursor + 0]);
            const int32_t r = int32_t(interleaved_stereo[i * 2 + 1]) + int32_t(track.interleaved_pcm[track.play_cursor + 1]);
            interleaved_stereo[i * 2 + 0] = static_cast<int16_t>(std::clamp<int32_t>(l, -32768, 32767));
            interleaved_stereo[i * 2 + 1] = static_cast<int16_t>(std::clamp<int32_t>(r, -32768, 32767));
            track.play_cursor += 2;
        }
        mixed = true;
    }
    return mixed;
}

void AudioHub::flush_capture_wav() {
    if (capture_flushed_ || capture_ring_.empty() || audio_dir_.empty()) return;
    capture_flushed_ = true;
    write_wav_file(audio_dir_ / "captured_stream.wav", capture_ring_.data(), capture_ring_.size(), 2, capture_rate_);
}

} // namespace n64_rt