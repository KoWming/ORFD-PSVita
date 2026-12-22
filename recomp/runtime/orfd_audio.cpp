#include "orfd_audio.hpp"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#endif

namespace orfd::recomp {

namespace {
#ifdef __vita__
struct VitaLwMutex {
    SceKernelLwMutexWork work{};
    bool created = false;
    explicit VitaLwMutex(const char* name) {
        created = (sceKernelCreateLwMutex(&work, name, SCE_KERNEL_MUTEX_ATTR_RECURSIVE, 0, nullptr) >= 0);
    }
    ~VitaLwMutex() {
        if (created) sceKernelDeleteLwMutex(&work);
    }
    void lock() { if (created) sceKernelLockLwMutex(&work, 1, nullptr); }
    void unlock() { if (created) sceKernelUnlockLwMutex(&work, 1); }
};
VitaLwMutex& vita_audio_mutex() {
    static VitaLwMutex m("orfd_audio_io");
    return m;
}
VitaLwMutex& vita_cmd_mutex() {
    static VitaLwMutex m("orfd_audio_cmd");
    return m;
}
struct AudioLockGuard {
    explicit AudioLockGuard(std::mutex&) { vita_audio_mutex().lock(); }
    ~AudioLockGuard() { vita_audio_mutex().unlock(); }
    AudioLockGuard(const AudioLockGuard&) = delete;
    AudioLockGuard& operator=(const AudioLockGuard&) = delete;
};
struct CmdLockGuard {
    CmdLockGuard() { vita_cmd_mutex().lock(); }
    ~CmdLockGuard() { vita_cmd_mutex().unlock(); }
    CmdLockGuard(const CmdLockGuard&) = delete;
    CmdLockGuard& operator=(const CmdLockGuard&) = delete;
};
#else
using AudioLockGuard = std::lock_guard<std::mutex>;
std::mutex& desktop_cmd_mutex() {
    static std::mutex m;
    return m;
}
struct CmdLockGuard {
    std::lock_guard<std::mutex> guard{desktop_cmd_mutex()};
};
#endif

// Non-blocking command mailbox so main game thread NEVER stalls waiting on audio flash fread()!
struct PendingAudioCmd {
    bool has_track = false;
    int track_number = -1; // < 0 means stop BGM
    bool has_sfx = false;
    bool sfx_stop = false;
    uint32_t sfx_offset = 0;
    uint32_t sfx_length = 0;
    uint32_t sfx_rate = 11111;
};
std::unordered_map<const AudioEngine*, PendingAudioCmd>& pending_cmd_map() {
    static std::unordered_map<const AudioEngine*, PendingAudioCmd> m;
    return m;
}

struct DeclickState {
    int32_t last_bgm_l = 0;
    int32_t last_bgm_r = 0;
    int32_t bgm_tail_l = 0;
    int32_t bgm_tail_r = 0;
    int bgm_tail_rem = 0;
    int32_t last_sfx = 0;
    int32_t sfx_tail_val = 0;
    int sfx_tail_rem = 0;
    uint32_t sfx_out_pos = 0;
    uint32_t sfx_out_total = 0;
};
std::unordered_map<const AudioEngine*, DeclickState>& declick_map() {
    static std::unordered_map<const AudioEngine*, DeclickState> m;
    return m;
}
inline int16_t soft_limit_s16(int32_t v) {
    constexpr int32_t kKnee = 29000;
    if (v > kKnee) {
        v = kKnee + ((v - kKnee) >> 2);
        if (v > 32767) v = 32767;
    } else if (v < -kKnee) {
        v = -kKnee - ((-v - kKnee) >> 2);
        if (v < -32768) v = -32768;
    }
    return static_cast<int16_t>(v);
}


#ifdef __vita__
// Direct sceIo file descriptor for ORFD_BGM.ADP (bypasses Vita newlib 1KB stdio buffer!)
std::unordered_map<const AudioEngine*, SceUID>& vita_adp_fd_map() {
    static std::unordered_map<const AudioEngine*, SceUID> m;
    return m;
}
#endif

constexpr int16_t kImaStepTable[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
};
constexpr int8_t kImaIndexTable[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8
};

inline uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
} // namespace

int16_t AudioEngine::ImaState::decode_nibble(uint8_t nibble) {
    const int32_t step = kImaStepTable[step_index];
    int32_t diff = step >> 3;
    if (nibble & 1u) diff += step >> 2;
    if (nibble & 2u) diff += step >> 1;
    if (nibble & 4u) diff += step;
    if (nibble & 8u) predictor -= diff;
    else predictor += diff;
    if (predictor > 32767) predictor = 32767;
    if (predictor < -32768) predictor = -32768;
    step_index += kImaIndexTable[nibble & 15u];
    if (step_index < 0) step_index = 0;
    if (step_index > 88) step_index = 88;
    return static_cast<int16_t>(predictor);
}

AudioEngine::AudioEngine() {
    // 256 KB buffer = ~11.8 seconds of 22050 Hz stereo IMA-ADPCM per single read (16x fewer VitaFS syscalls!)
    adp_io_buf_.resize(262144);
}

AudioEngine::~AudioEngine() {
    {
        CmdLockGuard cmd_lock;
        pending_cmd_map().erase(this);
    }
    AudioLockGuard lock(mutex_);
    declick_map().erase(this);
    if (bin_file_) std::fclose(bin_file_);
#ifdef __vita__
    auto it = vita_adp_fd_map().find(this);
    if (it != vita_adp_fd_map().end()) {
        if (it->second >= 0) sceIoClose(it->second);
        vita_adp_fd_map().erase(it);
    }
    adp_file_ = nullptr;
#else
    if (adp_file_) std::fclose(adp_file_);
#endif
}

bool AudioEngine::open_adp_pack(const std::string& adp_path) {
    AudioLockGuard lock(mutex_);
#ifdef __vita__
    SceUID fd = sceIoOpen(adp_path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    uint8_t hdr[12]{};
    if (sceIoRead(fd, hdr, 12) != 12 || std::memcmp(hdr, "ORFDADP1", 8) != 0) {
        sceIoClose(fd);
        return false;
    }
    const uint32_t count = read_u32_le(hdr + 8);
    if (count == 0 || count > 99) {
        sceIoClose(fd);
        return false;
    }
    std::vector<uint8_t> tab(count * 24u);
    if (sceIoRead(fd, tab.data(), static_cast<SceSize>(tab.size())) != static_cast<int>(tab.size())) {
        sceIoClose(fd);
        return false;
    }
    std::vector<AdpTrack> tracks(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* rec = tab.data() + i * 24u;
        tracks[i].track_number = read_u32_le(rec + 0);
        tracks[i].sample_rate = read_u32_le(rec + 4);
        tracks[i].channels = read_u32_le(rec + 8);
        tracks[i].data_offset = read_u32_le(rec + 12);
        tracks[i].data_bytes = read_u32_le(rec + 16);
        tracks[i].total_frames = read_u32_le(rec + 20);
    }
    auto it = vita_adp_fd_map().find(this);
    if (it != vita_adp_fd_map().end() && it->second >= 0) sceIoClose(it->second);
    vita_adp_fd_map()[this] = fd;
    adp_file_ = reinterpret_cast<std::FILE*>(1); // non-null sentinel on Vita
    adp_tracks_ = std::move(tracks);
    using_adp_ = true;
    return true;
#else
    std::FILE* f = std::fopen(adp_path.c_str(), "rb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IOFBF, 262144);
    uint8_t hdr[12]{};
    if (std::fread(hdr, 1, 12, f) != 12 || std::memcmp(hdr, "ORFDADP1", 8) != 0) {
        std::fclose(f);
        return false;
    }
    const uint32_t count = read_u32_le(hdr + 8);
    if (count == 0 || count > 99) {
        std::fclose(f);
        return false;
    }
    std::vector<AdpTrack> tracks(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint8_t rec[24]{};
        if (std::fread(rec, 1, 24, f) != 24) {
            std::fclose(f);
            return false;
        }
        tracks[i].track_number = read_u32_le(rec + 0);
        tracks[i].sample_rate = read_u32_le(rec + 4);
        tracks[i].channels = read_u32_le(rec + 8);
        tracks[i].data_offset = read_u32_le(rec + 12);
        tracks[i].data_bytes = read_u32_le(rec + 16);
        tracks[i].total_frames = read_u32_le(rec + 20);
    }
    if (adp_file_) std::fclose(adp_file_);
    adp_file_ = f;
    adp_tracks_ = std::move(tracks);
    using_adp_ = true;
    return true;
#endif
}

bool AudioEngine::open_cue_bin(const std::string& cue_path, const std::string& bin_path) {
    AudioLockGuard lock(mutex_);
    std::ifstream cue(cue_path);
    if (!cue) return false;
    std::FILE* bf = std::fopen(bin_path.c_str(), "rb");
    if (!bf) return false;
    if (std::fseek(bf, 0, SEEK_END) != 0) { std::fclose(bf); return false; }
    const long bin_len = std::ftell(bf);
    if (bin_len <= 0) { std::fclose(bf); return false; }
    const uint32_t total_sectors = static_cast<uint32_t>(bin_len / 2352);

    std::vector<CueTrack> tracks;
    std::string line;
    int cur_track = -1;
    bool cur_audio = false;
    while (std::getline(cue, line)) {
        std::istringstream iss(line);
        std::string tok;
        if (!(iss >> tok)) continue;
        if (tok == "TRACK") {
            int num = 0; std::string mode;
            if (iss >> num >> mode) {
                cur_track = num;
                cur_audio = (mode == "AUDIO");
            }
        } else if (tok == "INDEX" && cur_audio && cur_track > 0) {
            std::string idx_num, msf;
            if ((iss >> idx_num >> msf) && idx_num == "01") {
                int m = 0, s = 0, f = 0;
                if (std::sscanf(msf.c_str(), "%d:%d:%d", &m, &s, &f) == 3) {
                    CueTrack t;
                    t.number = cur_track;
                    t.start_sector = static_cast<uint32_t>((m * 60 + s) * 75 + f);
                    tracks.push_back(t);
                }
            }
        }
    }
    if (tracks.empty()) { std::fclose(bf); return false; }
    for (size_t i = 0; i < tracks.size(); ++i) {
        tracks[i].end_sector = (i + 1 < tracks.size()) ? tracks[i + 1].start_sector : total_sectors;
    }
    if (bin_file_) std::fclose(bin_file_);
    bin_file_ = bf;
    cue_tracks_ = std::move(tracks);
    if (!adp_file_) using_adp_ = false;
    return true;
}

void AudioEngine::attach_wav_bank(const uint8_t* wav_data, size_t wav_size) {
    AudioLockGuard lock(mutex_);
    wav_data_ = wav_data;
    wav_size_ = wav_size;
}

void AudioEngine::play_cd_track(int track_number) {
    current_track_.store(track_number);
    CmdLockGuard cmd_lock;
    auto& cmd = pending_cmd_map()[this];
    cmd.has_track = true;
    cmd.track_number = track_number;
}

void AudioEngine::stop_cd_track() {
    current_track_.store(-1);
    CmdLockGuard cmd_lock;
    auto& cmd = pending_cmd_map()[this];
    cmd.has_track = true;
    cmd.track_number = -1;
}

void AudioEngine::play_sfx_slice(uint32_t byte_offset, uint32_t byte_length, uint32_t sample_rate) {
    sfx_triggers_.fetch_add(1);
    CmdLockGuard cmd_lock;
    auto& cmd = pending_cmd_map()[this];
    cmd.has_sfx = true;
    cmd.sfx_stop = false;
    cmd.sfx_offset = byte_offset;
    cmd.sfx_length = byte_length;
    cmd.sfx_rate = sample_rate ? sample_rate : 11111u;
}

void AudioEngine::stop_sfx() {
    CmdLockGuard cmd_lock;
    auto& cmd = pending_cmd_map()[this];
    cmd.has_sfx = true;
    cmd.sfx_stop = true;
}

void AudioEngine::decode_bgm_frames(int16_t* dst, int frames) {
    std::memset(dst, 0, static_cast<size_t>(frames) * 4);
    if (!bgm_playing_) return;

    if (using_adp_ && adp_file_ && active_adp_.data_bytes > 0) {
        auto next_byte = [&]() -> int {
            if (adp_io_pos_ >= adp_io_len_) {
                if (adp_bytes_read_ >= active_adp_.data_bytes) {
                    // Loop track cleanly with 10ms anti-click fade-in
                    adp_bytes_read_ = 0;
                    ima_l_ = {};
                    ima_r_ = {};
                    bgm_fade_pos_ = 0;
                    auto& dc = declick_map()[this];
                    dc.bgm_tail_l = dc.last_bgm_l;
                    dc.bgm_tail_r = dc.last_bgm_r;
                    dc.bgm_tail_rem = 441;
#ifdef __vita__
                    auto it = vita_adp_fd_map().find(this);
                    if (it != vita_adp_fd_map().end() && it->second >= 0) {
                        sceIoLseek(it->second, static_cast<SceOff>(active_adp_.data_offset), SCE_SEEK_SET);
                    }
#else
                    std::fseek(adp_file_, static_cast<long>(active_adp_.data_offset), SEEK_SET);
#endif
                }
                const uint32_t rem = active_adp_.data_bytes - adp_bytes_read_;
                const size_t want = std::min<size_t>(adp_io_buf_.size(), rem);
#ifdef __vita__
                auto it = vita_adp_fd_map().find(this);
                int got = (it != vita_adp_fd_map().end() && it->second >= 0)
                              ? sceIoRead(it->second, adp_io_buf_.data(), static_cast<SceSize>(want))
                              : 0;
                adp_io_len_ = (got > 0) ? static_cast<size_t>(got) : 0u;
#else
                adp_io_len_ = std::fread(adp_io_buf_.data(), 1, want, adp_file_);
#endif
                adp_io_pos_ = 0;
                adp_bytes_read_ += static_cast<uint32_t>(adp_io_len_);
                if (adp_io_len_ == 0) return -1;
            }
            return adp_io_buf_[adp_io_pos_++];
        };
        auto step_src = [&]() -> bool {
            const int b = next_byte();
            if (b < 0) return false;
            adp_prev_l_ = adp_curr_l_;
            adp_prev_r_ = adp_curr_r_;
            // Packed stereo IMA-ADPCM: low nibble = Left, high nibble = Right
            adp_curr_l_ = ima_l_.decode_nibble(static_cast<uint8_t>(b & 0x0Fu));
            adp_curr_r_ = ima_r_.decode_nibble(static_cast<uint8_t>((b >> 4) & 0x0Fu));
            return true;
        };

        if (!adp_have_sample_) {
            if (!step_src()) return;
            adp_prev_l_ = adp_curr_l_;
            adp_prev_r_ = adp_curr_r_;
            adp_have_sample_ = true;
        }
        // Zero-float integer 2x linear upsample fast path for 22050 Hz -> 44100 Hz ORFD_BGM.ADP!
        if (active_adp_.sample_rate * 2u == static_cast<uint32_t>(kOutputRate)) {
            int phase_half = (adp_resample_phase_ >= 0.5) ? 1 : 0;
            for (int i = 0; i < frames; ++i) {
                if (phase_half == 0) {
                    dst[i * 2 + 0] = adp_prev_l_;
                    dst[i * 2 + 1] = adp_prev_r_;
                    phase_half = 1;
                } else {
                    dst[i * 2 + 0] = static_cast<int16_t>((static_cast<int32_t>(adp_prev_l_) + adp_curr_l_) >> 1);
                    dst[i * 2 + 1] = static_cast<int16_t>((static_cast<int32_t>(adp_prev_r_) + adp_curr_r_) >> 1);
                    phase_half = 0;
                    if (!step_src()) {
                        adp_resample_phase_ = 0.0;
                        return;
                    }
                }
            }
            adp_resample_phase_ = phase_half ? 0.5 : 0.0;
            return;
        }
        const double ratio = static_cast<double>(active_adp_.sample_rate) / static_cast<double>(kOutputRate);
        for (int i = 0; i < frames; ++i) {
            if (active_adp_.sample_rate == static_cast<uint32_t>(kOutputRate)) {
                dst[i * 2 + 0] = adp_curr_l_;
                dst[i * 2 + 1] = adp_curr_r_;
                step_src();
            } else {
                const double t = adp_resample_phase_;
                dst[i * 2 + 0] = static_cast<int16_t>(adp_prev_l_ + (adp_curr_l_ - adp_prev_l_) * t);
                dst[i * 2 + 1] = static_cast<int16_t>(adp_prev_r_ + (adp_curr_r_ - adp_prev_r_) * t);
                adp_resample_phase_ += ratio;
                while (adp_resample_phase_ >= 1.0) {
                    adp_resample_phase_ -= 1.0;
                    if (!step_src()) return;
                }
            }
        }
        return;
    }

    if (bin_file_ && cur_sector_end_ > cur_sector_start_) {
        int written = 0;
        while (written < frames) {
            if (sector_pos_bytes_ >= 2352) {
                if (cur_sector_ >= cur_sector_end_) cur_sector_ = cur_sector_start_;
                std::fseek(bin_file_, static_cast<long>(cur_sector_) * 2352L, SEEK_SET);
                if (std::fread(sector_buf_, 1, 2352, bin_file_) != 2352) {
                    bgm_playing_ = false;
                    return;
                }
                ++cur_sector_;
                sector_pos_bytes_ = 0;
            }
            const int avail_frames = (2352 - sector_pos_bytes_) / 4;
            const int take = std::min(frames - written, avail_frames);
            std::memcpy(dst + written * 2, sector_buf_ + sector_pos_bytes_, static_cast<size_t>(take) * 4);
            sector_pos_bytes_ += take * 4;
            written += take;
        }
    }
}

void AudioEngine::mix_stereo_44100(int16_t* out_interleaved, int frame_count) {
    // Drain non-blocking track/SFX commands submitted by main thread
    PendingAudioCmd cmd{};
    {
        CmdLockGuard cmd_lock;
        auto it = pending_cmd_map().find(this);
        if (it != pending_cmd_map().end()) {
            cmd = it->second;
            it->second = PendingAudioCmd{};
        }
    }

    AudioLockGuard lock(mutex_);
    auto& dc = declick_map()[this];
    if (cmd.has_track) {
        if (bgm_playing_ && (dc.last_bgm_l != 0 || dc.last_bgm_r != 0)) {
            dc.bgm_tail_l = dc.last_bgm_l;
            dc.bgm_tail_r = dc.last_bgm_r;
            dc.bgm_tail_rem = 441; // 10ms smooth tail fade-out on stop/switch (zero pop!)
        }
        if (cmd.track_number < 0) {
            bgm_playing_ = false;
        } else {
            bool started = false;
            if (using_adp_ && adp_file_) {
                for (const auto& t : adp_tracks_) {
                    if (static_cast<int>(t.track_number) == cmd.track_number) {
                        active_adp_ = t;
                        adp_bytes_read_ = 0;
                        adp_io_pos_ = adp_io_len_ = 0;
                        ima_l_ = {};
                        ima_r_ = {};
                        adp_resample_phase_ = 0.0;
                        adp_have_sample_ = false;
#ifdef __vita__
                        auto it = vita_adp_fd_map().find(this);
                        if (it != vita_adp_fd_map().end() && it->second >= 0) {
                            sceIoLseek(it->second, static_cast<SceOff>(t.data_offset), SCE_SEEK_SET);
                        }
#else
                        std::fseek(adp_file_, static_cast<long>(t.data_offset), SEEK_SET);
#endif
                        bgm_playing_ = true;
                        bgm_fade_pos_ = 0;
                        started = true;
                        break;
                    }
                }
            }
            if (!started && bin_file_) {
                for (const auto& t : cue_tracks_) {
                    if (t.number == cmd.track_number && t.end_sector > t.start_sector) {
                        cur_sector_start_ = t.start_sector;
                        cur_sector_end_ = t.end_sector;
                        cur_sector_ = t.start_sector;
                        sector_pos_bytes_ = 2352;
                        using_adp_ = false;
                        bgm_playing_ = true;
                        bgm_fade_pos_ = 0;
                        started = true;
                        break;
                    }
                }
            }
            if (!started) bgm_playing_ = false;
        }
    }

    if (cmd.has_sfx) {
        if (sfx_playing_ && dc.last_sfx != 0) {
            // Smooth 4ms release tail when stopping or interrupting an active SFX
            dc.sfx_tail_val = dc.last_sfx;
            dc.sfx_tail_rem = 176;
        }
        if (cmd.sfx_stop || !wav_data_ || cmd.sfx_offset >= wav_size_ || cmd.sfx_length == 0) {
            sfx_playing_ = false;
        } else {
            uint32_t rate = cmd.sfx_rate;
            uint32_t start_off = cmd.sfx_offset;
            uint32_t len = cmd.sfx_length;
            if (start_off + len > wav_size_) len = static_cast<uint32_t>(wav_size_ - start_off);

            // Parse RIFF/WAVE header accurately: clamp to exact 'data' chunk byte length!
            // Fixes all 36 WAV1..4.DAT entries that have an odd data_sz + 1-byte 0x00 RIFF pad
            // (0x00 in 8-bit unsigned PCM = -128 full-scale negative spike = loud tail pop!).
            if (cmd.sfx_offset >= 0x2Cu) {
                const uint32_t riff_off = cmd.sfx_offset - 0x2Cu;
                const uint8_t* riff = wav_data_ + riff_off;
                if (std::memcmp(riff, "RIFF", 4) == 0 && std::memcmp(riff + 8, "WAVE", 4) == 0) {
                    const uint32_t r = read_u32_le(riff + 24);
                    if (r >= 4000 && r <= 48000) rate = r;
                    // Locate exact 'data' subchunk within header
                    const uint32_t scan_end = std::min<uint32_t>(
                        static_cast<uint32_t>(wav_size_), riff_off + 128u);
                    uint32_t p = riff_off + 12u;
                    while (p + 8u <= scan_end) {
                        const uint32_t csz = read_u32_le(wav_data_ + p + 4u);
                        if (std::memcmp(wav_data_ + p, "data", 4) == 0) {
                            const uint32_t data_pos = p + 8u;
                            if (data_pos < wav_size_) {
                                start_off = data_pos;
                                const uint32_t max_avail = static_cast<uint32_t>(wav_size_ - start_off);
                                len = std::min<uint32_t>(std::min<uint32_t>(len, csz), max_avail);
                            }
                            break;
                        }
                        const uint32_t adv = 8u + csz + (csz & 1u);
                        if (adv == 0u || p + adv <= p) break;
                        p += adv;
                    }
                }
            }
            // Extra guard: strip any stray trailing 0x00 zero-pad byte after 8-bit silence (~128)
            while (len >= 8u && wav_data_[start_off + len - 1u] == 0u) {
                const uint8_t prev = wav_data_[start_off + len - 2u];
                if (prev >= 104u && prev <= 152u) --len;
                else break;
            }

            if (len == 0u) {
                sfx_playing_ = false;
            } else {
                sfx_offset_ = start_off;
                sfx_length_ = len;
                sfx_pos_ = 0.0;
                sfx_step_ = static_cast<double>(rate) / static_cast<double>(kOutputRate);
                dc.sfx_out_pos = 0;
                dc.sfx_out_total = static_cast<uint32_t>(
                    static_cast<double>(len) / std::max(0.05, sfx_step_) + 0.5);
                sfx_playing_ = true;
            }
        }
    }

    decode_bgm_frames(out_interleaved, frame_count);

    // Apply anti-click 10ms BGM fade-in + user BGM volume scaling + smooth stop/switch tail decay!
    const int bgm_v = bgm_vol_.load();
    const int32_t bgm_base_gain = (bgm_v * 256) / 100;
    for (int i = 0; i < frame_count; ++i) {
        int32_t l = 0, r = 0;
        if (bgm_playing_) {
            int32_t gain = bgm_base_gain;
            if (bgm_fade_pos_ < 441) {
                gain = (gain * bgm_fade_pos_) / 441;
                ++bgm_fade_pos_;
            }
            l = (static_cast<int32_t>(out_interleaved[i * 2 + 0]) * gain) >> 8;
            r = (static_cast<int32_t>(out_interleaved[i * 2 + 1]) * gain) >> 8;
        }
        if (dc.bgm_tail_rem > 0) {
            l += (dc.bgm_tail_l * dc.bgm_tail_rem) / 441;
            r += (dc.bgm_tail_r * dc.bgm_tail_rem) / 441;
            --dc.bgm_tail_rem;
        }
        dc.last_bgm_l = l;
        dc.last_bgm_r = r;
        out_interleaved[i * 2 + 0] = soft_limit_s16(l);
        out_interleaved[i * 2 + 1] = soft_limit_s16(r);
    }

    // Fixed-point 16.16 linear-interpolated 8-bit unsigned PCM SFX mixer with smooth attack/release envelope!
    const int sfx_v = sfx_vol_.load();
    const bool have_sfx_tail = (dc.sfx_tail_rem > 0);
    if ((sfx_playing_ && wav_data_ && sfx_length_ > 0 && sfx_v > 0) || have_sfx_tail) {
        uint64_t pos16 = static_cast<uint64_t>(sfx_pos_ * 65536.0);
        const uint64_t step16 = static_cast<uint64_t>(sfx_step_ * 65536.0 + 0.5);
        const uint64_t end16 = static_cast<uint64_t>(sfx_length_) << 16;
        const int32_t sfx_scale = (210 * sfx_v) / 100;
        const uint8_t* base = wav_data_ ? (wav_data_ + sfx_offset_) : nullptr;
        constexpr uint32_t kAttack = 64u;   // ~1.5ms click-free attack
        constexpr uint32_t kRelease = 256u; // ~5.8ms click-free natural tail fade-out

        for (int i = 0; i < frame_count; ++i) {
            int32_t s16 = 0;
            if (sfx_playing_ && base && sfx_v > 0) {
                if (pos16 >= end16) {
                    sfx_playing_ = false;
                    if (dc.last_sfx != 0) {
                        dc.sfx_tail_val = dc.last_sfx;
                        dc.sfx_tail_rem = 176;
                    }
                    dc.last_sfx = 0;
                } else {
                    const uint32_t idx = static_cast<uint32_t>(pos16 >> 16);
                    const uint32_t frac = static_cast<uint32_t>(pos16 & 0xFFFFu);
                    const int32_t a = static_cast<int32_t>(base[idx]) - 128;
                    const int32_t b = (idx + 1 < sfx_length_) ? (static_cast<int32_t>(base[idx + 1]) - 128) : a;
                    const int32_t interp = (a * static_cast<int32_t>(65536u - frac) + b * static_cast<int32_t>(frac)) >> 16;
                    int32_t env = 256;
                    if (dc.sfx_out_pos < kAttack) {
                        env = static_cast<int32_t>((dc.sfx_out_pos * 256u) / kAttack);
                    }
                    const uint32_t rem_out = (dc.sfx_out_total > dc.sfx_out_pos) ? (dc.sfx_out_total - dc.sfx_out_pos) : 0u;
                    if (rem_out < kRelease) {
                        const int32_t rel_env = static_cast<int32_t>((rem_out * 256u) / kRelease);
                        if (rel_env < env) env = rel_env;
                    }
                    s16 = ((interp * sfx_scale) * env) >> 8;
                    dc.last_sfx = s16;
                    ++dc.sfx_out_pos;
                    pos16 += step16;
                }
            }
            if (dc.sfx_tail_rem > 0) {
                s16 += (dc.sfx_tail_val * dc.sfx_tail_rem) / 176;
                --dc.sfx_tail_rem;
            }
            if (s16 != 0) {
                const int32_t l = static_cast<int32_t>(out_interleaved[i * 2 + 0]) + s16;
                const int32_t r = static_cast<int32_t>(out_interleaved[i * 2 + 1]) + s16;
                out_interleaved[i * 2 + 0] = soft_limit_s16(l);
                out_interleaved[i * 2 + 1] = soft_limit_s16(r);
            }
        }
        sfx_pos_ = static_cast<double>(pos16) / 65536.0;
    }
}

} // namespace orfd::recomp
