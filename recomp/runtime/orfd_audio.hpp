#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace orfd::recomp {

// Clean-room ORFD audio engine:
// - BGM: streams CD-DA tracks 2..35 from either:
//     (a) compact clean-room ORFD_BGM.ADP (4-bit IMA-ADPCM pack), OR
//     (b) original ORFD.cue + ORFD.bin (raw 2352-byte/sector 44.1kHz stereo PCM).
// - SFX: plays 8-bit unsigned PCM samples directly from WAV1..4.DAT EMS bytes
//   (triggered via INT F2h AH=2 with offset & byte length).
// Produces 44100 Hz 16-bit stereo interleaved PCM for PS Vita sceAudioOut or Desktop.
class AudioEngine {
public:
    static constexpr int kOutputRate = 44100;

    AudioEngine();
    ~AudioEngine();

    // Load compact IMA-ADPCM track pack (preferred on Vita for size & speed)
    bool open_adp_pack(const std::string& adp_path);

    // Load original CUE + BIN Red Book CD-DA image (fallback if .adp absent)
    bool open_cue_bin(const std::string& cue_path, const std::string& bin_path);

    // Attach read-only pointer to preloaded WAV1..4.DAT 967KB PCM buffer in EMS
    void attach_wav_bank(const uint8_t* wav_data, size_t wav_size);

    // HAL commands (INT F0h / INT F2h)
    void play_cd_track(int track_number); // 2..35, auto-loops
    void stop_cd_track();
    void play_sfx_slice(uint32_t byte_offset, uint32_t byte_length, uint32_t sample_rate = 11111);
    void stop_sfx();

    // Mix `frame_count` stereo int16 sample frames (2 * frame_count int16 values) at 44100 Hz.
    void mix_stereo_44100(int16_t* out_interleaved, int frame_count);

    // Volume control (0..100, default 100, lock-free atomic for Vita OSD / hotkeys)
    void set_bgm_volume(int percent) { bgm_vol_.store(percent < 0 ? 0 : (percent > 100 ? 100 : percent)); }
    void set_sfx_volume(int percent) { sfx_vol_.store(percent < 0 ? 0 : (percent > 100 ? 100 : percent)); }
    int bgm_volume() const { return bgm_vol_.load(); }
    int sfx_volume() const { return sfx_vol_.load(); }

    int current_track() const { return current_track_.load(); }
    uint64_t sfx_trigger_count() const { return sfx_triggers_.load(); }

private:
    struct CueTrack {
        int number = 0;
        uint32_t start_sector = 0;
        uint32_t end_sector = 0;
    };
    struct AdpTrack {
        uint32_t track_number = 0;
        uint32_t sample_rate = 44100;
        uint32_t channels = 2;
        uint32_t data_offset = 0;
        uint32_t data_bytes = 0;
        uint32_t total_frames = 0;
    };
    struct ImaState {
        int32_t predictor = 0;
        int32_t step_index = 0;
        int16_t decode_nibble(uint8_t nibble);
    };

    void decode_bgm_frames(int16_t* dst, int frames);

    std::mutex mutex_;
    // Raw CUE/BIN backend
    std::FILE* bin_file_ = nullptr;
    std::vector<CueTrack> cue_tracks_;
    uint32_t cur_sector_ = 0;
    uint32_t cur_sector_start_ = 0;
    uint32_t cur_sector_end_ = 0;
    uint8_t sector_buf_[2352]{};
    int sector_pos_bytes_ = 2352;

    // Compact IMA-ADPCM backend
    std::FILE* adp_file_ = nullptr;
    std::vector<AdpTrack> adp_tracks_;
    AdpTrack active_adp_{};
    uint32_t adp_bytes_read_ = 0;
    ImaState ima_l_{}, ima_r_{};
    std::vector<uint8_t> adp_io_buf_;
    size_t adp_io_pos_ = 0;
    size_t adp_io_len_ = 0;
    double adp_resample_phase_ = 0.0;
    int16_t adp_prev_l_ = 0, adp_prev_r_ = 0;
    int16_t adp_curr_l_ = 0, adp_curr_r_ = 0;
    bool adp_have_sample_ = false;

    bool bgm_playing_ = false;
    bool using_adp_ = false;
    int bgm_fade_pos_ = 0; // 10ms anti-click fade-in ramp (0..441 samples)
    std::atomic<int> current_track_{-1};
    std::atomic<int> bgm_vol_{100};
    std::atomic<int> sfx_vol_{100};

    // SFX state
    const uint8_t* wav_data_ = nullptr;
    size_t wav_size_ = 0;
    uint32_t sfx_offset_ = 0;
    uint32_t sfx_length_ = 0;
    double sfx_pos_ = 0.0;
    double sfx_step_ = 11111.0 / 44100.0;
    bool sfx_playing_ = false;
    std::atomic<uint64_t> sfx_triggers_{0};
};

} // namespace orfd::recomp
