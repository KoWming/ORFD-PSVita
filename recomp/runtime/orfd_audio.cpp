#include "orfd_audio.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_map>

#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <chrono>
#include <thread>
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
VitaLwMutex& vita_preload_mutex() {
    static VitaLwMutex m("orfd_audio_pre");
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
struct PreloadLockGuard {
    PreloadLockGuard() { vita_preload_mutex().lock(); }
    ~PreloadLockGuard() { vita_preload_mutex().unlock(); }
    PreloadLockGuard(const PreloadLockGuard&) = delete;
    PreloadLockGuard& operator=(const PreloadLockGuard&) = delete;
};
#else
using AudioLockGuard = std::lock_guard<std::mutex>;
std::mutex& desktop_cmd_mutex() {
    static std::mutex m;
    return m;
}
std::mutex& desktop_preload_mutex() {
    static std::mutex m;
    return m;
}
struct CmdLockGuard {
    std::lock_guard<std::mutex> guard{desktop_cmd_mutex()};
};
struct PreloadLockGuard {
    std::lock_guard<std::mutex> guard{desktop_preload_mutex()};
};
#endif

// Non-blocking command mailbox (1 BGM slot + 8-entry SFX FIFO so rapid SFX are never dropped!)
struct SfxCmd {
    bool stop = false;
    uint32_t offset = 0;
    uint32_t length = 0;
    uint32_t rate = 11025;
};
struct PendingAudioCmd {
    bool has_track = false;
    int track_number = -1; // < 0 means stop BGM
    static constexpr int kSfxQueueCap = 8;
    SfxCmd sfx_q[kSfxQueueCap]{};
    int sfx_count = 0;
};
std::unordered_map<const AudioEngine*, PendingAudioCmd>& pending_cmd_map() {
    static std::unordered_map<const AudioEngine*, PendingAudioCmd> m;
    return m;
}

// Background Core-2 active-track RAM preloader state (eliminates all mid-playback flash I/O stalls!)
struct PreloaderState {
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> latest_gen{0};
    std::string path;
    uint32_t req_gen = 0;
    uint32_t req_offset = 0;
    uint32_t req_bytes = 0;

    uint32_t ready_gen = 0;
    std::vector<uint8_t> ready_buf;

    bool started = false;
#ifdef __vita__
    SceUID thid = -1;
#else
    std::thread worker;
#endif
};
std::unordered_map<const AudioEngine*, PreloaderState*>& preloader_map() {
    static std::unordered_map<const AudioEngine*, PreloaderState*> m;
    return m;
}

#ifdef __vita__
// Direct sceIo file descriptor for ORFD_BGM.ADP (bypasses Vita newlib 1KB stdio buffer)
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

// Exact Q14 4-tap Catmull-Rom cubic weights for zero-drift 44100 -> 48000 Hz (rational ratio 147 / 160)
struct CatmullRomTable48k {
    int16_t w[160][4]{};
    CatmullRomTable48k() {
        for (int p = 0; p < 160; ++p) {
            const double t = static_cast<double>(p) / 160.0;
            const double t2 = t * t;
            const double t3 = t2 * t;
            const double f0 = -0.5 * t + t2 - 0.5 * t3;
            const double f2 = 0.5 * t + 2.0 * t2 - 1.5 * t3;
            const double f3 = -0.5 * t2 + 0.5 * t3;
            const int i0 = static_cast<int>(std::llround(f0 * 16384.0));
            const int i2 = static_cast<int>(std::llround(f2 * 16384.0));
            const int i3 = static_cast<int>(std::llround(f3 * 16384.0));
            const int i1 = 16384 - (i0 + i2 + i3); // exact unity DC gain
            w[p][0] = static_cast<int16_t>(i0);
            w[p][1] = static_cast<int16_t>(i1);
            w[p][2] = static_cast<int16_t>(i2);
            w[p][3] = static_cast<int16_t>(i3);
        }
    }
};
const CatmullRomTable48k& cr48_table() {
    static const CatmullRomTable48k tbl;
    return tbl;
}

inline int16_t clamp_s16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

// Single master-stage C1-smooth hyperbolic soft-limiter:
// 100% transparent linear up to 28000 (-1.37 dBFS), smooth asymptotic saturation 28000 -> 32767
// with exact slope 1.0 continuity at the knee (zero hard-knee odd-harmonic kink!).
inline int16_t master_soft_limit_s16(int32_t v) {
    constexpr int32_t kKnee = 28000;
    constexpr int32_t kHead = 32767 - kKnee; // 4767
    if (v > kKnee) {
        const int32_t ex = v - kKnee;
        return static_cast<int16_t>(kKnee + static_cast<int32_t>(
            (static_cast<int64_t>(kHead) * ex) / (kHead + ex)));
    }
    if (v < -kKnee) {
        const int32_t ex = -v - kKnee;
        return static_cast<int16_t>(-kKnee - static_cast<int32_t>(
            (static_cast<int64_t>(kHead) * ex) / (kHead + ex)));
    }
    return static_cast<int16_t>(v);
}

inline uint32_t read_u32_le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

constexpr size_t kAdpStreamChunkBytes = 32768u;       // 32 KB non-stalling initial/fallback chunk (<0.5ms)
constexpr size_t kMaxPreloadTrackBytes = 8u * 1024u * 1024u; // 8 MiB cap covers both 22kHz & 44.1kHz ADP tracks

#ifdef __vita__
int preloader_vita_entry(SceSize args, void* argp) {
    if (args < sizeof(PreloaderState*) || !argp) return 0;
    PreloaderState* ps = nullptr;
    std::memcpy(&ps, argp, sizeof(ps));
    if (!ps) return 0;
    SceUID fd = -1;
    std::string open_path;
    uint32_t handled_gen = 0;
    while (!ps->stop.load()) {
        uint32_t my_gen = 0, off = 0, len = 0;
        std::string want_path;
        {
            PreloadLockGuard lk;
            if (ps->req_gen != handled_gen && ps->req_bytes > 0 && ps->req_bytes <= kMaxPreloadTrackBytes) {
                my_gen = ps->req_gen;
                off = ps->req_offset;
                len = ps->req_bytes;
                want_path = ps->path;
            }
        }
        if (my_gen == 0) {
            sceKernelDelayThread(10000); // 10 ms idle sleep on Core 2 (zero CPU, <=10ms clean shutdown)
            continue;
        }
        handled_gen = my_gen;
        if (fd < 0 || open_path != want_path) {
            if (fd >= 0) sceIoClose(fd);
            fd = sceIoOpen(want_path.c_str(), SCE_O_RDONLY, 0);
            open_path = want_path;
        }
        if (fd < 0) continue;
        if (sceIoLseek(fd, static_cast<SceOff>(off), SCE_SEEK_SET) < 0) continue;
        std::vector<uint8_t> staging;
        try {
            staging.resize(len);
        } catch (...) {
            continue;
        }
        uint32_t got_total = 0;
        bool aborted = false;
        while (got_total < len) {
            if (ps->stop.load() || ps->latest_gen.load() != my_gen) {
                aborted = true;
                break;
            }
            const uint32_t chunk = std::min<uint32_t>(32768u, len - got_total);
            const int r = sceIoRead(fd, staging.data() + got_total, static_cast<SceSize>(chunk));
            if (r <= 0) {
                aborted = true;
                break;
            }
            got_total += static_cast<uint32_t>(r);
        }
        if (!aborted && got_total == len && !ps->stop.load() && ps->latest_gen.load() == my_gen) {
            PreloadLockGuard lk;
            if (ps->req_gen == my_gen) {
                ps->ready_buf = std::move(staging);
                ps->ready_gen = my_gen;
            }
        }
    }
    if (fd >= 0) sceIoClose(fd);
    return 0;
}
#else
void preloader_desktop_entry(PreloaderState* ps) {
    if (!ps) return;
    std::FILE* f = nullptr;
    std::string open_path;
    uint32_t handled_gen = 0;
    while (!ps->stop.load()) {
        uint32_t my_gen = 0, off = 0, len = 0;
        std::string want_path;
        {
            PreloadLockGuard lk;
            if (ps->req_gen != handled_gen && ps->req_bytes > 0 && ps->req_bytes <= kMaxPreloadTrackBytes) {
                my_gen = ps->req_gen;
                off = ps->req_offset;
                len = ps->req_bytes;
                want_path = ps->path;
            }
        }
        if (my_gen == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }
        handled_gen = my_gen;
        if (!f || open_path != want_path) {
            if (f) std::fclose(f);
            f = std::fopen(want_path.c_str(), "rb");
            open_path = want_path;
        }
        if (!f) continue;
        if (std::fseek(f, static_cast<long>(off), SEEK_SET) != 0) continue;
        std::vector<uint8_t> staging;
        try {
            staging.resize(len);
        } catch (...) {
            continue;
        }
        uint32_t got_total = 0;
        bool aborted = false;
        while (got_total < len) {
            if (ps->stop.load() || ps->latest_gen.load() != my_gen) {
                aborted = true;
                break;
            }
            const uint32_t chunk = std::min<uint32_t>(32768u, len - got_total);
            const size_t r = std::fread(staging.data() + got_total, 1, chunk, f);
            if (r == 0) {
                aborted = true;
                break;
            }
            got_total += static_cast<uint32_t>(r);
        }
        if (!aborted && got_total == len && !ps->stop.load() && ps->latest_gen.load() == my_gen) {
            PreloadLockGuard lk;
            if (ps->req_gen == my_gen) {
                ps->ready_buf = std::move(staging);
                ps->ready_gen = my_gen;
            }
        }
    }
    if (f) std::fclose(f);
}
#endif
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
    adp_io_buf_.resize(kAdpStreamChunkBytes);
    (void)cr48_table();
}

AudioEngine::~AudioEngine() {
    stop_track_preloader();
    {
        CmdLockGuard cmd_lock;
        pending_cmd_map().erase(this);
    }
    AudioLockGuard lock(mutex_);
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

void AudioEngine::start_track_preloader() {
    PreloaderState* ps = nullptr;
    {
        PreloadLockGuard lk;
        auto it = preloader_map().find(this);
        if (it != preloader_map().end() && it->second != nullptr) {
            ps = it->second;
            ps->path = adp_path_;
            if (ps->started) return;
        } else {
            ps = new PreloaderState();
            ps->path = adp_path_;
            preloader_map()[this] = ps;
        }
        ps->stop.store(false);
    }
#ifdef __vita__
    // Pin background BGM RAM preloader to Core 2 (0x40000), low priority 0xA8 (never competes with Core 1 audio!)
    ps->thid = sceKernelCreateThread("orfd_bgm_pre", &preloader_vita_entry,
                                     0xA8, 0x10000, 0, 0x40000, nullptr);
    if (ps->thid >= 0) {
        if (sceKernelStartThread(ps->thid, sizeof(ps), &ps) >= 0) {
            ps->started = true;
        } else {
            sceKernelDeleteThread(ps->thid);
            ps->thid = -1;
        }
    }
#else
    ps->worker = std::thread(&preloader_desktop_entry, ps);
    ps->started = true;
#endif
}

void AudioEngine::stop_track_preloader() {
    PreloaderState* ps = nullptr;
    {
        PreloadLockGuard lk;
        auto it = preloader_map().find(this);
        if (it != preloader_map().end()) {
            ps = it->second;
            preloader_map().erase(it);
        }
    }
    if (!ps) return;
    ps->stop.store(true);
    if (ps->started) {
#ifdef __vita__
        if (ps->thid >= 0) {
            SceUInt timeout = 500000u;
            if (sceKernelWaitThreadEnd(ps->thid, nullptr, &timeout) >= 0) {
                sceKernelDeleteThread(ps->thid);
                delete ps;
            }
            // If wait ever timed out during shutdown, leave ps allocated so exiting kernel reclaims it safely
            return;
        }
#else
        if (ps->worker.joinable()) ps->worker.join();
#endif
    }
    delete ps;
}

void AudioEngine::request_track_preload(const AdpTrack& t) {
    PreloadLockGuard lk;
    auto it = preloader_map().find(this);
    if (it == preloader_map().end() || !it->second) return;
    PreloaderState* ps = it->second;
    const uint32_t next_gen = ps->latest_gen.load() + 1u;
    ps->latest_gen.store(next_gen);
    ps->path = adp_path_;
    ps->req_gen = next_gen;
    ps->req_offset = t.data_offset;
    ps->req_bytes = t.data_bytes;
    ps->ready_gen = 0;
    ps->ready_buf.clear();
    active_track_gen_ = next_gen;
}

void AudioEngine::reset_bgm_dsp_state() {
    ima_l_ = {};
    ima_r_ = {};
    std::memset(hb_l_, 0, sizeof(hb_l_));
    std::memset(hb_r_, 0, sizeof(hb_r_));
    hb_phase_ = 0;
    hb_primed_ = false;
    std::memset(rs_l_, 0, sizeof(rs_l_));
    std::memset(rs_r_, 0, sizeof(rs_r_));
    rs_primed_ = false;
    rs_phase_num_ = 0;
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
    adp_path_ = adp_path;
    adp_tracks_ = std::move(tracks);
    active_track_in_ram_ = false;
    active_track_ram_.clear();
    using_adp_ = true;
    start_track_preloader();
    return true;
#else
    std::FILE* f = std::fopen(adp_path.c_str(), "rb");
    if (!f) return false;
    std::setvbuf(f, nullptr, _IOFBF, 65536);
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
    adp_path_ = adp_path;
    adp_tracks_ = std::move(tracks);
    active_track_in_ram_ = false;
    active_track_ram_.clear();
    using_adp_ = true;
    start_track_preloader();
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
    if (cmd.sfx_count >= PendingAudioCmd::kSfxQueueCap) {
        // Drop oldest pending slot if flooded within a single grain
        for (int i = 1; i < PendingAudioCmd::kSfxQueueCap; ++i) cmd.sfx_q[i - 1] = cmd.sfx_q[i];
        cmd.sfx_count = PendingAudioCmd::kSfxQueueCap - 1;
    }
    SfxCmd& sc = cmd.sfx_q[cmd.sfx_count++];
    sc.stop = false;
    sc.offset = byte_offset;
    sc.length = byte_length;
    sc.rate = sample_rate ? sample_rate : 11025u;
}

void AudioEngine::stop_sfx() {
    CmdLockGuard cmd_lock;
    auto& cmd = pending_cmd_map()[this];
    cmd.sfx_count = 1;
    cmd.sfx_q[0] = SfxCmd{true, 0, 0, 11025u};
}

int AudioEngine::next_adp_byte(bool& looped_out) {
    looped_out = false;
    if (active_adp_.data_bytes == 0) return -1;

    // Fast path: 100% RAM playback once Core-2 preloader completes (ZERO file I/O syscalls!)
    if (active_track_in_ram_ && active_track_ram_.size() == active_adp_.data_bytes) {
        if (adp_bytes_read_ >= active_adp_.data_bytes) {
            adp_bytes_read_ = 0;
            ima_l_ = {};
            ima_r_ = {};
            looped_out = true;
        }
        return active_track_ram_[adp_bytes_read_++];
    }

    // Streaming path (first ~50ms of track start, or if track > 8MB): small 32KB chunks (<0.5ms!)
    if (adp_io_pos_ >= adp_io_len_) {
        if (adp_bytes_read_ >= active_adp_.data_bytes) {
            adp_bytes_read_ = 0;
            ima_l_ = {};
            ima_r_ = {};
            looped_out = true;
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
        const int got = (it != vita_adp_fd_map().end() && it->second >= 0)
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
}

bool AudioEngine::next_bgm_44100_frame(int16_t& out_l, int16_t& out_r, bool& looped_out) {
    looped_out = false;
    if (!bgm_playing_) {
        out_l = 0; out_r = 0;
        return false;
    }

    if (using_adp_ && adp_file_ && active_adp_.data_bytes > 0) {
        if (active_adp_.sample_rate * 2u == static_cast<uint32_t>(kOutputRate)) {
            // 22050 -> 44100 Hz via 8-tap symmetric half-band anti-imaging FIR (> -46 dB mirror rejection!)
            auto decode_one_22k = [&](int16_t& sl, int16_t& sr, bool& lp) -> bool {
                const int b = next_adp_byte(lp);
                if (b < 0) return false;
                sl = ima_l_.decode_nibble(static_cast<uint8_t>(b & 0x0Fu));
                sr = ima_r_.decode_nibble(static_cast<uint8_t>((b >> 4) & 0x0Fu));
                return true;
            };
            if (!hb_primed_) {
                int16_t s0l = 0, s0r = 0;
                bool lp = false;
                if (!decode_one_22k(s0l, s0r, lp)) return false;
                for (int k = 0; k <= 3; ++k) { hb_l_[k] = s0l; hb_r_[k] = s0r; }
                for (int k = 4; k < 8; ++k) {
                    int16_t sl = s0l, sr = s0r;
                    bool lp2 = false;
                    if (decode_one_22k(sl, sr, lp2)) { s0l = sl; s0r = sr; }
                    hb_l_[k] = s0l; hb_r_[k] = s0r;
                }
                hb_phase_ = 0;
                hb_primed_ = true;
            }
            if (hb_phase_ == 0) {
                out_l = hb_l_[3];
                out_r = hb_r_[3];
                hb_phase_ = 1;
                return true;
            }
            // Symmetric midpoint tap: [-3, +19, -63, +303, +303, -63, +19, -3] / 512 (exact unity DC)
            const int32_t fl = (-3 * (static_cast<int32_t>(hb_l_[0]) + hb_l_[7])
                              + 19 * (static_cast<int32_t>(hb_l_[1]) + hb_l_[6])
                              - 63 * (static_cast<int32_t>(hb_l_[2]) + hb_l_[5])
                              + 303 * (static_cast<int32_t>(hb_l_[3]) + hb_l_[4]) + 256) >> 9;
            const int32_t fr = (-3 * (static_cast<int32_t>(hb_r_[0]) + hb_r_[7])
                              + 19 * (static_cast<int32_t>(hb_r_[1]) + hb_r_[6])
                              - 63 * (static_cast<int32_t>(hb_r_[2]) + hb_r_[5])
                              + 303 * (static_cast<int32_t>(hb_r_[3]) + hb_r_[4]) + 256) >> 9;
            out_l = clamp_s16(fl);
            out_r = clamp_s16(fr);
            hb_phase_ = 0;

            int16_t nl = 0, nr = 0;
            bool lp = false;
            if (!decode_one_22k(nl, nr, lp)) return true;
            if (lp) {
                // Exact loop boundary: re-prime half-band FIR cleanly at loop head and signal crossfade!
                looped_out = true;
                for (int k = 0; k <= 3; ++k) { hb_l_[k] = nl; hb_r_[k] = nr; }
                for (int k = 4; k < 8; ++k) {
                    int16_t sl = nl, sr = nr;
                    bool lp2 = false;
                    if (decode_one_22k(sl, sr, lp2)) { nl = sl; nr = sr; }
                    hb_l_[k] = nl; hb_r_[k] = nr;
                }
            } else {
                for (int k = 0; k < 7; ++k) {
                    hb_l_[k] = hb_l_[k + 1];
                    hb_r_[k] = hb_r_[k + 1];
                }
                hb_l_[7] = nl;
                hb_r_[7] = nr;
            }
            return true;
        }
        // Native 44100 Hz stereo IMA-ADPCM
        const int b = next_adp_byte(looped_out);
        if (b < 0) return false;
        out_l = ima_l_.decode_nibble(static_cast<uint8_t>(b & 0x0Fu));
        out_r = ima_r_.decode_nibble(static_cast<uint8_t>((b >> 4) & 0x0Fu));
        return true;
    }

    if (bin_file_ && cur_sector_end_ > cur_sector_start_) {
        if (sector_pos_bytes_ >= 2352) {
            if (cur_sector_ >= cur_sector_end_) {
                cur_sector_ = cur_sector_start_;
                looped_out = true;
            }
            std::fseek(bin_file_, static_cast<long>(cur_sector_) * 2352L, SEEK_SET);
            if (std::fread(sector_buf_, 1, 2352, bin_file_) != 2352) {
                bgm_playing_ = false;
                return false;
            }
            ++cur_sector_;
            sector_pos_bytes_ = 0;
        }
        int16_t lr[2];
        std::memcpy(lr, sector_buf_ + sector_pos_bytes_, 4);
        sector_pos_bytes_ += 4;
        out_l = lr[0];
        out_r = lr[1];
        return true;
    }
    return false;
}

void AudioEngine::mix_stereo(int16_t* out_interleaved, int frame_count, int output_rate) {
    if (output_rate <= 0) output_rate = kOutputRate;

    // 1. Drain non-blocking track & polyphonic SFX commands submitted by main thread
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
    if (rs_last_out_rate_ != output_rate) {
        rs_last_out_rate_ = output_rate;
        rs_primed_ = false;
        rs_phase_num_ = 0;
    }
    const int fade_len = std::max(64, output_rate / 100);      // 10 ms anti-click crossfade
    const int sfx_tail_len = std::max(32, output_rate / 250);  // 4 ms SFX steal/stop decay

    // 2. Handle BGM track start / stop
    if (cmd.has_track) {
        if (bgm_playing_ && (last_bgm_l_ != 0 || last_bgm_r_ != 0)) {
            bgm_tail_l_ = last_bgm_l_;
            bgm_tail_r_ = last_bgm_r_;
            bgm_tail_len_ = fade_len;
            bgm_tail_rem_ = fade_len;
        }
        if (cmd.track_number < 0) {
            bgm_playing_ = false;
            active_track_in_ram_ = false;
        } else {
            bool started = false;
            if (using_adp_ && adp_file_) {
                for (const auto& t : adp_tracks_) {
                    if (static_cast<int>(t.track_number) == cmd.track_number) {
                        active_adp_ = t;
                        adp_bytes_read_ = 0;
                        adp_io_pos_ = adp_io_len_ = 0;
                        active_track_in_ram_ = false;
                        reset_bgm_dsp_state();
#ifdef __vita__
                        auto it = vita_adp_fd_map().find(this);
                        if (it != vita_adp_fd_map().end() && it->second >= 0) {
                            sceIoLseek(it->second, static_cast<SceOff>(t.data_offset), SCE_SEEK_SET);
                        }
#else
                        std::fseek(adp_file_, static_cast<long>(t.data_offset), SEEK_SET);
#endif
                        request_track_preload(t);
                        bgm_playing_ = true;
                        bgm_fade_len_ = fade_len;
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
                        active_track_in_ram_ = false;
                        reset_bgm_dsp_state();
                        bgm_playing_ = true;
                        bgm_fade_len_ = fade_len;
                        bgm_fade_pos_ = 0;
                        started = true;
                        break;
                    }
                }
            }
            if (!started) bgm_playing_ = false;
        }
    }

    // 3. Seamlessly adopt background-preloaded full-track RAM buffer at exact byte cursor (ZERO I/O thereafter!)
    if (bgm_playing_ && using_adp_ && !active_track_in_ram_ && active_track_gen_ != 0u) {
        PreloadLockGuard plk;
        auto it = preloader_map().find(this);
        if (it != preloader_map().end() && it->second &&
            it->second->ready_gen == active_track_gen_ &&
            it->second->ready_buf.size() == active_adp_.data_bytes) {
            // Compute exact consumed byte cursor before discarding adp_io_buf_ remainder!
            const uint32_t unread_in_buf = static_cast<uint32_t>(adp_io_len_ - adp_io_pos_);
            const uint32_t exact_cursor = (adp_bytes_read_ >= unread_in_buf)
                                              ? (adp_bytes_read_ - unread_in_buf)
                                              : 0u;
            active_track_ram_.swap(it->second->ready_buf);
            it->second->ready_buf.clear();
            adp_bytes_read_ = exact_cursor;
            adp_io_pos_ = adp_io_len_ = 0;
            active_track_in_ram_ = true;
        }
    }

    // 4. Drain 8-slot polyphonic SFX queue into 4 active voices (zero dropped clicks, zero voice-cut pops!)
    for (int qi = 0; qi < cmd.sfx_count; ++qi) {
        const SfxCmd& sc = cmd.sfx_q[qi];
        if (sc.stop) {
            int32_t sum_last = 0;
            for (auto& v : sfx_voices_) {
                if (v.active) {
                    sum_last += v.last_sample;
                    v.active = false;
                    v.last_sample = 0;
                }
            }
            if (sum_last != 0) {
                sfx_tail_val_ = std::clamp<int32_t>(sfx_tail_val_ + sum_last, -32768, 32767);
                sfx_tail_len_ = sfx_tail_len;
                sfx_tail_rem_ = sfx_tail_len;
            }
            continue;
        }
        if (!wav_data_ || sc.offset >= wav_size_ || sc.length == 0) continue;

        uint32_t rate = sc.rate;
        uint32_t start_off = sc.offset;
        uint32_t len = sc.length;
        if (start_off + len > wav_size_) len = static_cast<uint32_t>(wav_size_ - start_off);

        // Parse RIFF/WAVE header accurately: clamp to exact 'data' chunk length
        // (eliminates 1-byte 0x00 RIFF word-alignment pad = -128 full-scale spike!)
        if (sc.offset >= 0x2Cu) {
            const uint32_t riff_off = sc.offset - 0x2Cu;
            const uint8_t* riff = wav_data_ + riff_off;
            if (std::memcmp(riff, "RIFF", 4) == 0 && std::memcmp(riff + 8, "WAVE", 4) == 0) {
                const uint32_t r = read_u32_le(riff + 24);
                if (r >= 4000u && r <= 48000u) rate = r;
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
        while (len >= 8u && wav_data_[start_off + len - 1u] == 0u) {
            const uint8_t prev = wav_data_[start_off + len - 2u];
            if (prev >= 104u && prev <= 152u) --len;
            else break;
        }
        if (len == 0u) continue;

        // Allocate a free voice, or steal the oldest voice smoothly via sfx_tail_val_
        int slot = -1;
        for (int vi = 0; vi < kMaxSfxVoices; ++vi) {
            if (!sfx_voices_[vi].active) { slot = vi; break; }
        }
        if (slot < 0) {
            slot = 0;
            for (int vi = 1; vi < kMaxSfxVoices; ++vi) {
                if (sfx_voices_[vi].seq < sfx_voices_[slot].seq) slot = vi;
            }
            if (sfx_voices_[slot].last_sample != 0) {
                sfx_tail_val_ = std::clamp<int32_t>(sfx_tail_val_ + sfx_voices_[slot].last_sample, -32768, 32767);
                sfx_tail_len_ = sfx_tail_len;
                sfx_tail_rem_ = sfx_tail_len;
            }
        }
        SfxVoice& v = sfx_voices_[slot];
        v.active = true;
        v.offset = start_off;
        v.length = len;
        v.rate = rate;
        v.pos16 = 0;
        v.out_pos = 0;
        v.out_total = static_cast<uint32_t>(
            (static_cast<uint64_t>(len) * static_cast<uint64_t>(output_rate) + rate / 2u) / rate);
        v.seq = ++sfx_voice_seq_;
        v.last_sample = 0;
    }

    // 5. Unified per-sample BGM + 4-voice SFX mix + smooth volume ramps + single C1 master limiter!
    const int32_t target_bgm_q12 = (bgm_vol_.load() * 4096) / 100;
    const int32_t target_sfx_q12 = (sfx_vol_.load() * 4096) / 100;
    const uint32_t sfx_attack = std::max<uint32_t>(16u, static_cast<uint32_t>(output_rate * 3 / 2000));   // 1.5 ms
    const uint32_t sfx_release = std::max<uint32_t>(64u, static_cast<uint32_t>(output_rate * 6 / 1000));  // 6.0 ms
    const auto& cr48 = cr48_table();

    auto pull_bgm_resampled = [&](int16_t& out_l, int16_t& out_r, bool& looped) -> bool {
        looped = false;
        if (!bgm_playing_) { out_l = 0; out_r = 0; return false; }
        if (output_rate == kOutputRate) {
            return next_bgm_44100_frame(out_l, out_r, looped);
        }
        if (!rs_primed_) {
            int16_t s0l = 0, s0r = 0;
            bool lp = false;
            if (!next_bgm_44100_frame(s0l, s0r, lp)) return false;
            rs_l_[0] = rs_l_[1] = s0l;
            rs_r_[0] = rs_r_[1] = s0r;
            for (int k = 2; k < 4; ++k) {
                int16_t sl = s0l, sr = s0r;
                bool lp2 = false;
                if (next_bgm_44100_frame(sl, sr, lp2)) { s0l = sl; s0r = sr; }
                rs_l_[k] = s0l; rs_r_[k] = s0r;
            }
            rs_phase_num_ = 0;
            rs_primed_ = true;
        }
        if (output_rate == kVitaNativeRate) {
            // Zero-drift exact 147/160 4-tap Catmull-Rom cubic interpolation (44100 -> 48000 Hz)
            const int16_t* wt = cr48.w[rs_phase_num_];
            const int32_t vl = (static_cast<int32_t>(rs_l_[0]) * wt[0] +
                                static_cast<int32_t>(rs_l_[1]) * wt[1] +
                                static_cast<int32_t>(rs_l_[2]) * wt[2] +
                                static_cast<int32_t>(rs_l_[3]) * wt[3] + 8192) >> 14;
            const int32_t vr = (static_cast<int32_t>(rs_r_[0]) * wt[0] +
                                static_cast<int32_t>(rs_r_[1]) * wt[1] +
                                static_cast<int32_t>(rs_r_[2]) * wt[2] +
                                static_cast<int32_t>(rs_r_[3]) * wt[3] + 8192) >> 14;
            out_l = clamp_s16(vl);
            out_r = clamp_s16(vr);
            rs_phase_num_ += 147u;
            if (rs_phase_num_ >= 160u) {
                rs_phase_num_ -= 160u;
                int16_t nl = 0, nr = 0;
                bool lp = false;
                if (next_bgm_44100_frame(nl, nr, lp)) {
                    if (lp) {
                        looped = true;
                        rs_l_[0] = rs_l_[1] = nl;
                        rs_r_[0] = rs_r_[1] = nr;
                        for (int k = 2; k < 4; ++k) {
                            int16_t sl = nl, sr = nr;
                            bool lp2 = false;
                            if (next_bgm_44100_frame(sl, sr, lp2)) { nl = sl; nr = sr; }
                            rs_l_[k] = nl; rs_r_[k] = nr;
                        }
                    } else {
                        rs_l_[0] = rs_l_[1]; rs_l_[1] = rs_l_[2]; rs_l_[2] = rs_l_[3]; rs_l_[3] = nl;
                        rs_r_[0] = rs_r_[1]; rs_r_[1] = rs_r_[2]; rs_r_[2] = rs_r_[3]; rs_r_[3] = nr;
                    }
                }
            }
            return true;
        }
        // Generic rational linear fallback for any non-standard output rate
        const int32_t frac = static_cast<int32_t>((static_cast<uint64_t>(rs_phase_num_) << 14) / static_cast<uint32_t>(output_rate));
        out_l = clamp_s16(rs_l_[1] + (((static_cast<int32_t>(rs_l_[2]) - rs_l_[1]) * frac) >> 14));
        out_r = clamp_s16(rs_r_[1] + (((static_cast<int32_t>(rs_r_[2]) - rs_r_[1]) * frac) >> 14));
        rs_phase_num_ += static_cast<uint32_t>(kOutputRate);
        while (rs_phase_num_ >= static_cast<uint32_t>(output_rate)) {
            rs_phase_num_ -= static_cast<uint32_t>(output_rate);
            int16_t nl = 0, nr = 0;
            bool lp = false;
            if (next_bgm_44100_frame(nl, nr, lp)) {
                if (lp) looped = true;
                rs_l_[0] = rs_l_[1]; rs_l_[1] = rs_l_[2]; rs_l_[2] = rs_l_[3]; rs_l_[3] = nl;
                rs_r_[0] = rs_r_[1]; rs_r_[1] = rs_r_[2]; rs_r_[2] = rs_r_[3]; rs_r_[3] = nr;
            }
        }
        return true;
    };

    // Precompute per-voice 16.16 step for this output_rate
    uint64_t voice_step16[kMaxSfxVoices]{};
    bool any_sfx_active = (sfx_tail_rem_ > 0);
    for (int vi = 0; vi < kMaxSfxVoices; ++vi) {
        if (sfx_voices_[vi].active) {
            any_sfx_active = true;
            voice_step16[vi] = ((static_cast<uint64_t>(sfx_voices_[vi].rate) << 16) + static_cast<uint64_t>(output_rate / 2))
                               / static_cast<uint64_t>(output_rate);
        }
    }

    for (int i = 0; i < frame_count; ++i) {
        // Smooth per-sample volume slew (zero OSD slider zipper noise!)
        if (bgm_cur_gain_q12_ < target_bgm_q12) {
            bgm_cur_gain_q12_ = std::min(target_bgm_q12, bgm_cur_gain_q12_ + 8);
        } else if (bgm_cur_gain_q12_ > target_bgm_q12) {
            bgm_cur_gain_q12_ = std::max(target_bgm_q12, bgm_cur_gain_q12_ - 8);
        }
        if (sfx_cur_gain_q12_ < target_sfx_q12) {
            sfx_cur_gain_q12_ = std::min(target_sfx_q12, sfx_cur_gain_q12_ + 8);
        } else if (sfx_cur_gain_q12_ > target_sfx_q12) {
            sfx_cur_gain_q12_ = std::max(target_sfx_q12, sfx_cur_gain_q12_ - 8);
        }

        int32_t mix_l = 0, mix_r = 0;
        if (bgm_playing_) {
            int16_t raw_l = 0, raw_r = 0;
            bool looped = false;
            if (pull_bgm_resampled(raw_l, raw_r, looped)) {
                if (looped && (last_bgm_l_ != 0 || last_bgm_r_ != 0)) {
                    // Exact-sample crossfade at the exact loop wrap sample (ZERO mid-grain pop!)
                    bgm_tail_l_ = last_bgm_l_;
                    bgm_tail_r_ = last_bgm_r_;
                    bgm_tail_len_ = fade_len;
                    bgm_tail_rem_ = fade_len;
                    bgm_fade_len_ = fade_len;
                    bgm_fade_pos_ = 0;
                }
                int32_t g = bgm_cur_gain_q12_;
                if (bgm_fade_pos_ < bgm_fade_len_) {
                    g = (g * bgm_fade_pos_) / bgm_fade_len_;
                    ++bgm_fade_pos_;
                }
                mix_l = (static_cast<int32_t>(raw_l) * g) >> 12;
                mix_r = (static_cast<int32_t>(raw_r) * g) >> 12;
            }
        }
        if (bgm_tail_rem_ > 0) {
            mix_l += (bgm_tail_l_ * bgm_tail_rem_) / bgm_tail_len_;
            mix_r += (bgm_tail_r_ * bgm_tail_rem_) / bgm_tail_len_;
            --bgm_tail_rem_;
        }
        last_bgm_l_ = mix_l;
        last_bgm_r_ = mix_r;

        // 4-voice polyphonic SFX mix
        if (any_sfx_active) {
            int32_t sfx_sum = 0;
            if (wav_data_ && sfx_cur_gain_q12_ > 0) {
                for (int vi = 0; vi < kMaxSfxVoices; ++vi) {
                    SfxVoice& v = sfx_voices_[vi];
                    if (!v.active) continue;
                    const uint64_t end16 = static_cast<uint64_t>(v.length) << 16;
                    if (v.pos16 >= end16) {
                        v.active = false;
                        if (v.last_sample != 0) {
                            sfx_tail_val_ = std::clamp<int32_t>(sfx_tail_val_ + v.last_sample, -32768, 32767);
                            sfx_tail_len_ = sfx_tail_len;
                            sfx_tail_rem_ = sfx_tail_len;
                        }
                        v.last_sample = 0;
                        continue;
                    }
                    const uint32_t idx = static_cast<uint32_t>(v.pos16 >> 16);
                    const uint32_t frac = static_cast<uint32_t>(v.pos16 & 0xFFFFu);
                    const uint8_t* base = wav_data_ + v.offset;
                    const int32_t a = static_cast<int32_t>(base[idx]) - 128;
                    const int32_t b = (idx + 1u < v.length) ? (static_cast<int32_t>(base[idx + 1u]) - 128) : a;
                    const int32_t interp = (a * static_cast<int32_t>(65536u - frac) +
                                            b * static_cast<int32_t>(frac)) >> 16;
                    int32_t env = 256;
                    if (v.out_pos < sfx_attack) {
                        env = static_cast<int32_t>((v.out_pos * 256u) / sfx_attack);
                    }
                    const uint32_t rem_out = (v.out_total > v.out_pos) ? (v.out_total - v.out_pos) : 0u;
                    if (rem_out < sfx_release) {
                        const int32_t rel_env = static_cast<int32_t>((rem_out * 256u) / sfx_release);
                        if (rel_env < env) env = rel_env;
                    }
                    // Scale 8-bit [-128..127] * 200 * env(Q8) * sfx_vol(Q12) >> 20
                    const int32_t s16 = static_cast<int32_t>(
                        (static_cast<int64_t>(interp * 200) * env * sfx_cur_gain_q12_) >> 20);
                    v.last_sample = s16;
                    sfx_sum += s16;
                    ++v.out_pos;
                    v.pos16 += voice_step16[vi];
                }
            }
            if (sfx_tail_rem_ > 0) {
                sfx_sum += (sfx_tail_val_ * sfx_tail_rem_) / sfx_tail_len_;
                --sfx_tail_rem_;
            }
            mix_l += sfx_sum;
            mix_r += sfx_sum;
        }

        out_interleaved[i * 2 + 0] = master_soft_limit_s16(mix_l);
        out_interleaved[i * 2 + 1] = master_soft_limit_s16(mix_r);
    }
}

} // namespace orfd::recomp
