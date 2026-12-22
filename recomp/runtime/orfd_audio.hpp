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
//     (a) compact clean-room ORFD_BGM.ADP (4-bit IMA-ADPCM pack), with fast 32KB start
//         + background full-track RAM preload (zero flash I/O stalls during gameplay/loops!), OR
//     (b) original ORFD.cue + ORFD.bin (raw 2352-byte/sector 44.1kHz stereo PCM).
//   Uses an 8-tap symmetric half-band anti-imaging FIR (for 22050 Hz ADP) + zero-drift
//   4-tap Catmull-Rom cubic resampler to output native 44100 Hz or 48000 Hz stereo PCM,
//   with exact-sample loop/switch crossfading and per-sample volume smoothing.
// - SFX: 4-voice polyphonic mixer with 8-slot lock-free-friendly queue playing 8-bit unsigned
//   PCM directly from WAV1..4.DAT EMS bytes (INT F2h AH=2), with RIFF data-chunk clamping
//   and smooth attack/release de-click envelopes.
// - Master output: single final-stage C1-smooth hyperbolic soft-limiter (linear up to 28000).
class AudioEngine {
public:
    static constexpr int kOutputRate = 44100;
    static constexpr int kVitaNativeRate = 48000;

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

    // Mix `frame_count` stereo int16 sample frames (2 * frame_count int16 values) at output_rate (44100 or 48000 Hz).
    void mix_stereo(int16_t* out_interleaved, int frame_count, int output_rate = kOutputRate);
    void mix_stereo_44100(int16_t* out_interleaved, int frame_count) {
        mix_stereo(out_interleaved, frame_count, kOutputRate);
    }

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

    // Pull one 44100 Hz stereo BGM frame (handles 22050 Hz 8-tap half-band FIR upsampling,
    // 44100 Hz ADP, and raw CUE/BIN; sets looped_out=true at exact EOF wrap sample).
    bool next_bgm_44100_frame(int16_t& out_l, int16_t& out_r, bool& looped_out);
    int next_adp_byte(bool& looped_out);
    void reset_bgm_dsp_state();
    void start_track_preloader();
    void stop_track_preloader();
    void request_track_preload(const AdpTrack& t);

    std::mutex mutex_;
    // Raw CUE/BIN backend
    std::FILE* bin_file_ = nullptr;
    std::vector<CueTrack> cue_tracks_;
    uint32_t cur_sector_ = 0;
    uint32_t cur_sector_start_ = 0;
    uint32_t cur_sector_end_ = 0;
    uint8_t sector_buf_[2352]{};
    int sector_pos_bytes_ = 2352;

    // Compact IMA-ADPCM backend + zero-stall active-track RAM cache
    std::string adp_path_;
    std::FILE* adp_file_ = nullptr;
    std::vector<AdpTrack> adp_tracks_;
    AdpTrack active_adp_{};
    uint32_t adp_bytes_read_ = 0;
    ImaState ima_l_{}, ima_r_{};
    std::vector<uint8_t> adp_io_buf_; // 32 KB non-stalling initial/fallback stream chunk
    size_t adp_io_pos_ = 0;
    size_t adp_io_len_ = 0;
    std::vector<uint8_t> active_track_ram_;
    bool active_track_in_ram_ = false;
    uint32_t active_track_gen_ = 0;

    // 8-tap half-band anti-imaging FIR ring for 22050 -> 44100 Hz upsampling
    int16_t hb_l_[8]{};
    int16_t hb_r_[8]{};
    int hb_phase_ = 0;
    bool hb_primed_ = false;

    // Zero-drift rational 4-tap Catmull-Rom cubic resampler (44100 Hz -> output_rate)
    int16_t rs_l_[4]{};
    int16_t rs_r_[4]{};
    bool rs_primed_ = false;
    uint32_t rs_phase_num_ = 0;
    int rs_last_out_rate_ = kOutputRate;

    // Per-sample smooth BGM gain & exact-sample loop/switch crossfade state
    bool bgm_playing_ = false;
    bool using_adp_ = false;
    int bgm_fade_pos_ = 0;
    int bgm_fade_len_ = 480;
    int32_t bgm_cur_gain_q12_ = 4096;
    int32_t last_bgm_l_ = 0;
    int32_t last_bgm_r_ = 0;
    int32_t bgm_tail_l_ = 0;
    int32_t bgm_tail_r_ = 0;
    int bgm_tail_rem_ = 0;
    int bgm_tail_len_ = 480;
    std::atomic<int> current_track_{-1};
    std::atomic<int> bgm_vol_{100};
    std::atomic<int> sfx_vol_{100};

    // 4-voice polyphonic SFX bank & mixer
    static constexpr int kMaxSfxVoices = 4;
    struct SfxVoice {
        bool active = false;
        uint32_t offset = 0;
        uint32_t length = 0;
        uint32_t rate = 11025;
        uint64_t pos16 = 0;
        uint32_t out_pos = 0;
        uint32_t out_total = 0;
        uint64_t seq = 0;
        int32_t last_sample = 0;
    };
    const uint8_t* wav_data_ = nullptr;
    size_t wav_size_ = 0;
    std::array<SfxVoice, kMaxSfxVoices> sfx_voices_{};
    uint64_t sfx_voice_seq_ = 0;
    int32_t sfx_cur_gain_q12_ = 4096;
    int32_t sfx_tail_val_ = 0;
    int sfx_tail_rem_ = 0;
    int sfx_tail_len_ = 192;
    std::atomic<uint64_t> sfx_triggers_{0};
};

} // namespace orfd::recomp
