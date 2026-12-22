#include "orfd_hal.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <sstream>
#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <chrono>
#include <condition_variable>
#include <dirent.h>
#include <mutex>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#endif

namespace orfd::recomp {

extern uint32_t g_orfd_vga_write_seq;

namespace {
struct QuitModuleSignal {};
struct ReturnToTitleSignal {};

inline uint16_t r16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t r32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline void w16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void w32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

std::string upper_trim_83(const char raw12[12]) {
    std::string base(raw12, 8);
    std::string ext(raw12 + 8, 4);
    auto trim = [](std::string& s) {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\0')) s.pop_back();
        for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    };
    trim(base);
    trim(ext);
    if (!ext.empty() && ext[0] == '.') return base + ext;
    return ext.empty() ? base : (base + "." + ext);
}

std::string normalize_name(const std::string& raw) {
    std::string s = raw;
    // Strip optional drive prefix like "a:" or "A:"
    if (s.size() >= 2 && s[1] == ':') s = s.substr(2);
    // Strip directory prefix if any
    const auto slash = s.find_last_of("/\\");
    if (slash != std::string::npos) s = s.substr(slash + 1);
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
struct DataDirCache {
    bool scanned = false;
    std::unordered_map<std::string, std::string> files; // UPPERCASE -> full path
    // Async background-preloaded 25MB OR.DAT in RAM + cached MZ module images (.DAT):
    // Cold boot enters Title immediately (<0.2s), while Core 2 finishes streaming OR.DAT in ~0.4s!
    std::vector<uint8_t> or_dat_mem;
    std::atomic<bool> or_dat_ready{false};
    std::atomic<bool> preload_abort{false};
    std::string preload_path;
    uint32_t preload_size = 0;
    uint32_t or_dat_pos = 0;
    std::unordered_map<std::string, std::vector<uint8_t>> module_images;
#ifdef __vita__
    SceUID preload_thid = -1;
#else
    std::thread preload_thread;
#endif
    // Background Instant Save State writer (pinned to PS Vita Core 2, sleeps at 0% CPU when idle!)
    struct PendingStateJob {
        std::string state_dir;
        uint32_t seq_id = 0;
        uint32_t module_id = 0;
        uint32_t module_fingerprint = 0;
        uint64_t timestamp_us = 0;
        std::vector<uint8_t> raw_payload;
    };
    PendingStateJob state_job;
    std::atomic<bool> state_writer_busy{false};
    std::atomic<bool> state_writer_stop{false};
    uint8_t quit_snap_wait_ticks = 0;
#ifdef __vita__
    SceUID state_writer_thid = -1;
    SceUID state_writer_sema = -1;
#else
    std::thread state_writer_thread;
    std::mutex state_writer_mtx;
    std::condition_variable state_writer_cv;
    bool state_writer_has_work = false;
#endif
};
std::unordered_map<const Machine*, DataDirCache>& dir_cache_map() {
    static std::unordered_map<const Machine*, DataDirCache> s_map;
    return s_map;
}
DataDirCache& dir_cache(const Machine* m)   { return dir_cache_map()[m]; }

void run_or_dat_preload_worker(DataDirCache* dc) {
    if (!dc || dc->preload_path.empty() || dc->preload_size == 0) return;
    std::vector<uint8_t> buf;
    try {
        buf.resize(dc->preload_size);
    } catch (...) {
        return;
    }
    constexpr uint32_t kChunk = 1024u * 1024u; // 1 MB chunks -> only 25 syscalls!
    uint32_t offset = 0;
    bool ok = true;
#ifdef __vita__
    SceUID fd = sceIoOpen(dc->preload_path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return;
    while (offset < dc->preload_size) {
        if (dc->preload_abort.load(std::memory_order_acquire)) { ok = false; break; }
        const uint32_t want = std::min<uint32_t>(kChunk, dc->preload_size - offset);
        const int got = sceIoRead(fd, buf.data() + offset, static_cast<SceSize>(want));
        if (got <= 0) { ok = false; break; }
        offset += static_cast<uint32_t>(got);
    }
    sceIoClose(fd);
#else
    std::FILE* f = std::fopen(dc->preload_path.c_str(), "rb");
    if (!f) return;
    std::setvbuf(f, nullptr, _IOFBF, 262144);
    while (offset < dc->preload_size) {
        if (dc->preload_abort.load(std::memory_order_acquire)) { ok = false; break; }
        const uint32_t want = std::min<uint32_t>(kChunk, dc->preload_size - offset);
        const size_t got = std::fread(buf.data() + offset, 1, want, f);
        if (got == 0) { ok = false; break; }
        offset += static_cast<uint32_t>(got);
    }
    std::fclose(f);
#endif
    if (ok && offset == dc->preload_size && !dc->preload_abort.load(std::memory_order_acquire)) {
        dc->or_dat_mem.swap(buf);
        dc->or_dat_ready.store(true, std::memory_order_release);
    }
}

#ifdef __vita__
int vita_preload_thread_entry(SceSize args, void* argp) {
    if (args < sizeof(DataDirCache*) || !argp) return 0;
    DataDirCache* dc = nullptr;
    std::memcpy(&dc, argp, sizeof(dc));
    run_or_dat_preload_worker(dc);
    return 0;
}
#endif

bool stop_or_dat_preload(DataDirCache& dc) {
    dc.preload_abort.store(true, std::memory_order_release);
#ifdef __vita__
    bool joined = true;
    if (dc.preload_thid >= 0) {
        SceUInt timeout = 1000000u; // 1.0s bounded wait so exit never stalls on storage I/O
        const int wrc = sceKernelWaitThreadEnd(dc.preload_thid, nullptr, &timeout);
        if (wrc >= 0) {
            sceKernelDeleteThread(dc.preload_thid);
        } else {
            joined = false;
        }
        dc.preload_thid = -1;
    }
    dc.or_dat_ready.store(false, std::memory_order_release);
    if (joined) {
        dc.or_dat_mem.clear();
        dc.preload_abort.store(false, std::memory_order_release);
    }
    return joined;
#else
    if (dc.preload_thread.joinable()) {
        dc.preload_thread.join();
    }
    dc.or_dat_ready.store(false, std::memory_order_release);
    dc.or_dat_mem.clear();
    dc.preload_abort.store(false, std::memory_order_release);
    return true;
#endif
}

void start_or_dat_preload(DataDirCache& dc, const std::string& path, uint32_t file_size, bool sync_mode) {
    stop_or_dat_preload(dc);
    if (file_size == 0 || file_size > 48u * 1024u * 1024u) return;
    dc.preload_path = path;
    dc.preload_size = file_size;
    if (sync_mode) {
        run_or_dat_preload_worker(&dc);
        return;
    }
#ifdef __vita__
    // Pin background OR.DAT preloader to PS Vita CPU Core 2 (0x40000) at low priority (0xA8)
    // so Core 0 (main game) and Core 1 (audio) have ZERO contention during cold boot!
    dc.preload_thid = sceKernelCreateThread("orfd_preload", &vita_preload_thread_entry,
                                            0xA8, 0x10000, 0, 0x40000, nullptr);
    if (dc.preload_thid >= 0) {
        DataDirCache* self = &dc;
        if (sceKernelStartThread(dc.preload_thid, sizeof(self), &self) < 0) {
            sceKernelDeleteThread(dc.preload_thid);
            dc.preload_thid = -1;
        }
    }
#else
    dc.preload_thread = std::thread([&dc]() { run_or_dat_preload_worker(&dc); });
#endif
}

void scan_data_dir(const std::string& dir, DataDirCache& cache) {
    cache.files.clear();
    cache.scanned = false;
#ifdef __vita__
    SceUID dfd = sceIoDopen(dir.c_str());
    if (dfd >= 0) {
        SceIoDirent ent{};
        while (sceIoDread(dfd, &ent) > 0) {
            if (ent.d_name[0] == '\0' || ent.d_name[0] == '.') continue;
            std::string raw(ent.d_name);
            std::string up = raw;
            for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cache.files[up] = dir + "/" + raw;
        }
        sceIoDclose(dfd);
        cache.scanned = true;
    }
#else
    if (DIR* d = opendir(dir.c_str())) {
        while (struct dirent* ent = readdir(d)) {
            if (!ent->d_name[0] || ent->d_name[0] == '.') continue;
            std::string raw(ent->d_name);
            std::string up = raw;
            for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            cache.files[up] = dir + "/" + raw;
        }
        closedir(d);
        cache.scanned = true;
    }
#endif
}

// --- Clean-Room Instant Save State (ORSS v1) CRC32, Fast LZ Codec, Atomic File I/O & Core-2 Writer ---
constexpr uint32_t kOrssVersion = 1u;
constexpr uint32_t kOrssFlagCompressed = 1u;

struct OrssHeader {
    char magic[4];              // 0..3:   "ORSS"
    uint32_t version;           // 4..7:   1
    uint32_t seq_id;            // 8..11:  Monotonic sequence across auto_a / auto_b
    uint32_t module_id;         // 12..15: 0=ORFIELD, 1=ORBTL, 2=SFIGHT, 3=NEKORUN
    uint32_t module_fingerprint;// 16..19: CRC32 of .DAT image bytes
    uint32_t raw_size;          // 20..23: Uncompressed payload byte length
    uint32_t comp_size;         // 24..27: Stored payload byte length
    uint32_t payload_crc32;     // 28..31: IEEE CRC32 of stored payload bytes
    uint32_t flags;             // 32..35: bit0 = LZ compressed
    uint32_t timestamp_lo;      // 36..39: Capture clock timestamp low 32b
    uint32_t timestamp_hi;      // 40..43: Capture clock timestamp high 32b
    uint32_t reserved[4];       // 44..59: Zeroed for future use
    uint32_t header_crc32;      // 60..63: IEEE CRC32 of bytes 0..59
};
static_assert(sizeof(OrssHeader) == 64u, "OrssHeader must be 64 bytes");

uint32_t crc32_calc(const uint8_t* data, size_t len, uint32_t seed = 0u) {
    // Thread-safe C++17 function-local static init (shared safely between Core 0 and Core 2)
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = seed ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

// Fast clean-room LZ77 hash compressor (0 external deps, ~10ms for 2 MiB on ARM32 Cortex-A9):
//   tag < 0x80: literal run of (tag + 1) bytes (1..128)
//   tag >= 0x80: back-reference match of ((tag & 0x7F) + 4) bytes (4..131), followed by u16 LE dist (1..65535)
void orss_compress(const uint8_t* src, size_t len, std::vector<uint8_t>& out) {
    out.clear();
    out.reserve(len / 2u + 64u);
    if (len == 0) return;

    constexpr size_t kHashBits = 12;
    constexpr size_t kHashSize = 1u << kHashBits;
    constexpr uint32_t kEmpty = 0xFFFFFFFFu;
    std::vector<uint32_t> ht(kHashSize, kEmpty);

    auto hash4 = [](const uint8_t* p) -> uint32_t {
        const uint32_t v = static_cast<uint32_t>(p[0]) |
                           (static_cast<uint32_t>(p[1]) << 8) |
                           (static_cast<uint32_t>(p[2]) << 16) |
                           (static_cast<uint32_t>(p[3]) << 24);
        return (v * 2654435761u) >> (32u - kHashBits);
    };

    size_t pos = 0;
    size_t lit_start = 0;
    auto flush_literals = [&](size_t end_pos) {
        while (lit_start < end_pos) {
            const size_t chunk = std::min<size_t>(128u, end_pos - lit_start);
            out.push_back(static_cast<uint8_t>(chunk - 1u));
            out.insert(out.end(), src + lit_start, src + lit_start + chunk);
            lit_start += chunk;
        }
    };

    while (pos + 4u <= len) {
        const uint32_t h = hash4(src + pos);
        const uint32_t prev = ht[h];
        ht[h] = static_cast<uint32_t>(pos);

        if (prev != kEmpty && pos > prev && (pos - prev) <= 65535u &&
            std::memcmp(src + prev, src + pos, 4u) == 0) {
            size_t mlen = 4u;
            const size_t max_m = std::min<size_t>(131u, len - pos);
            while (mlen < max_m && src[prev + mlen] == src[pos + mlen]) {
                ++mlen;
            }
            flush_literals(pos);
            const uint16_t dist = static_cast<uint16_t>(pos - prev);
            out.push_back(static_cast<uint8_t>(0x80u | (mlen - 4u)));
            out.push_back(static_cast<uint8_t>(dist & 0xFFu));
            out.push_back(static_cast<uint8_t>(dist >> 8));
            pos += mlen;
            lit_start = pos;
        } else {
            ++pos;
        }
    }
    flush_literals(len);
}

bool orss_decompress(const uint8_t* src, size_t comp_len, size_t expected_raw_len, std::vector<uint8_t>& out) {
    out.assign(expected_raw_len, 0);
    size_t sp = 0;
    size_t dp = 0;
    while (sp < comp_len) {
        const uint8_t tag = src[sp++];
        if ((tag & 0x80u) == 0u) {
            const size_t lit_len = static_cast<size_t>(tag) + 1u;
            if (sp + lit_len > comp_len || dp + lit_len > expected_raw_len) return false;
            std::memcpy(out.data() + dp, src + sp, lit_len);
            sp += lit_len;
            dp += lit_len;
        } else {
            if (sp + 2u > comp_len) return false;
            const size_t mlen = static_cast<size_t>(tag & 0x7Fu) + 4u;
            const size_t dist = static_cast<size_t>(src[sp]) | (static_cast<size_t>(src[sp + 1u]) << 8);
            sp += 2u;
            if (dist == 0u || dist > dp || dp + mlen > expected_raw_len) return false;
            for (size_t i = 0; i < mlen; ++i) {
                out[dp] = out[dp - dist];
                ++dp;
            }
        }
    }
    return dp == expected_raw_len;
}

void ensure_dir_exists(const std::string& path) {
    if (path.empty()) return;
#ifdef __vita__
    sceIoMkdir(path.c_str(), 0777);
#else
    ::mkdir(path.c_str(), 0755);
#endif
}

bool atomic_write_file(const std::string& dst_path, const void* data, size_t size) {
    const std::string tmp_path = dst_path + ".tmp";
    const uint8_t* ptr = static_cast<const uint8_t*>(data);
#ifdef __vita__
    SceUID fd = sceIoOpen(tmp_path.c_str(), SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return false;
    size_t written = 0;
    bool ok = true;
    while (written < size) {
        const size_t chunk = std::min<size_t>(262144u, size - written);
        const int w = sceIoWrite(fd, ptr + written, static_cast<SceSize>(chunk));
        if (w <= 0) { ok = false; break; }
        written += static_cast<size_t>(w);
    }
    sceIoClose(fd);
    if (!ok || written != size) {
        sceIoRemove(tmp_path.c_str());
        return false;
    }
    sceIoRemove(dst_path.c_str());
    if (sceIoRename(tmp_path.c_str(), dst_path.c_str()) < 0) {
        sceIoRemove(tmp_path.c_str());
        return false;
    }
    return true;
#else
    std::FILE* f = std::fopen(tmp_path.c_str(), "wb");
    if (!f) return false;
    const bool ok = (size == 0 || std::fwrite(ptr, 1, size, f) == size) && (std::fflush(f) == 0);
    if (ok) {
        (void)::fsync(fileno(f));
    }
    std::fclose(f);
    if (!ok) {
        std::remove(tmp_path.c_str());
        return false;
    }
    if (std::rename(tmp_path.c_str(), dst_path.c_str()) != 0) {
        std::remove(dst_path.c_str());
        if (std::rename(tmp_path.c_str(), dst_path.c_str()) != 0) {
            std::remove(tmp_path.c_str());
            return false;
        }
    }
    return true;
#endif
}

bool read_whole_file(const std::string& path, std::vector<uint8_t>& out, size_t max_bytes = 16u * 1024u * 1024u) {
    out.clear();
#ifdef __vita__
    SceIoStat st{};
    if (sceIoGetstat(path.c_str(), &st) < 0 || st.st_size <= 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
        return false;
    }
    SceUID fd = sceIoOpen(path.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    out.resize(static_cast<size_t>(st.st_size));
    size_t got_total = 0;
    while (got_total < out.size()) {
        const int r = sceIoRead(fd, out.data() + got_total, static_cast<SceSize>(std::min<size_t>(262144u, out.size() - got_total)));
        if (r <= 0) break;
        got_total += static_cast<size_t>(r);
    }
    sceIoClose(fd);
    return got_total == out.size();
#else
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    if (std::fseek(f, 0, SEEK_END) != 0) { std::fclose(f); return false; }
    const long sz = std::ftell(f);
    if (sz <= 0 || static_cast<size_t>(sz) > max_bytes) { std::fclose(f); return false; }
    std::fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return got == out.size();
#endif
}

void remove_file_quiet(const std::string& path) {
#ifdef __vita__
    sceIoRemove(path.c_str());
#else
    std::remove(path.c_str());
#endif
}

std::string slot_path(const std::string& state_dir, uint32_t seq_id) {
    return state_dir + ((seq_id & 1u) ? "/auto_b.orss" : "/auto_a.orss");
}

std::string guard_path(const std::string& state_dir) {
    return state_dir + "/resume.guard";
}

bool write_state_job_to_disk(const DataDirCache::PendingStateJob& job) {
    if (job.state_dir.empty() || job.raw_payload.empty()) return false;
    ensure_dir_exists(job.state_dir);

    std::vector<uint8_t> comp;
    orss_compress(job.raw_payload.data(), job.raw_payload.size(), comp);
    const bool use_comp = !comp.empty() && comp.size() < job.raw_payload.size();
    const uint8_t* body_ptr = use_comp ? comp.data() : job.raw_payload.data();
    const size_t body_len = use_comp ? comp.size() : job.raw_payload.size();

    OrssHeader hdr{};
    hdr.magic[0] = 'O'; hdr.magic[1] = 'R'; hdr.magic[2] = 'S'; hdr.magic[3] = 'S';
    hdr.version = kOrssVersion;
    hdr.seq_id = job.seq_id;
    hdr.module_id = job.module_id;
    hdr.module_fingerprint = job.module_fingerprint;
    hdr.raw_size = static_cast<uint32_t>(job.raw_payload.size());
    hdr.comp_size = static_cast<uint32_t>(body_len);
    hdr.payload_crc32 = crc32_calc(body_ptr, body_len);
    hdr.flags = use_comp ? kOrssFlagCompressed : 0u;
    hdr.timestamp_lo = static_cast<uint32_t>(job.timestamp_us & 0xFFFFFFFFu);
    hdr.timestamp_hi = static_cast<uint32_t>(job.timestamp_us >> 32);
    hdr.header_crc32 = crc32_calc(reinterpret_cast<const uint8_t*>(&hdr), sizeof(OrssHeader) - 4u);

    std::vector<uint8_t> file_buf(sizeof(OrssHeader) + body_len);
    std::memcpy(file_buf.data(), &hdr, sizeof(OrssHeader));
    std::memcpy(file_buf.data() + sizeof(OrssHeader), body_ptr, body_len);
    return atomic_write_file(slot_path(job.state_dir, job.seq_id), file_buf.data(), file_buf.size());
}

#ifdef __vita__
int vita_state_writer_entry(SceSize args, void* argp) {
    if (args < sizeof(DataDirCache*) || !argp) return 0;
    DataDirCache* dc = nullptr;
    std::memcpy(&dc, argp, sizeof(dc));
    if (!dc) return 0;
    while (!dc->state_writer_stop.load(std::memory_order_acquire)) {
        if (sceKernelWaitSema(dc->state_writer_sema, 1, nullptr) < 0) break;
        if (dc->state_writer_stop.load(std::memory_order_acquire)) break;
        if (dc->state_writer_busy.load(std::memory_order_acquire)) {
            (void)write_state_job_to_disk(dc->state_job);
            dc->state_writer_busy.store(false, std::memory_order_release);
        }
    }
    return 0;
}
#endif

void ensure_state_writer_started(DataDirCache& dc) {
#ifdef __vita__
    if (dc.state_writer_thid >= 0) return;
    dc.state_writer_stop.store(false, std::memory_order_release);
    dc.state_writer_busy.store(false, std::memory_order_release);
    dc.state_writer_sema = sceKernelCreateSema("orfd_ss_sem", 0, 0, 1, nullptr);
    if (dc.state_writer_sema < 0) return;
    // Pin background save-state compressor/writer to PS Vita Core 2 (0x40000), low priority 0xA8
    dc.state_writer_thid = sceKernelCreateThread("orfd_sstate", &vita_state_writer_entry,
                                                 0xA8, 0x20000, 0, 0x40000, nullptr);
    if (dc.state_writer_thid < 0) {
        sceKernelDeleteSema(dc.state_writer_sema);
        dc.state_writer_sema = -1;
        return;
    }
    DataDirCache* self = &dc;
    if (sceKernelStartThread(dc.state_writer_thid, sizeof(self), &self) < 0) {
        sceKernelDeleteThread(dc.state_writer_thid);
        sceKernelDeleteSema(dc.state_writer_sema);
        dc.state_writer_thid = -1;
        dc.state_writer_sema = -1;
    }
#else
    if (dc.state_writer_thread.joinable()) return;
    dc.state_writer_stop.store(false, std::memory_order_release);
    dc.state_writer_busy.store(false, std::memory_order_release);
    dc.state_writer_has_work = false;
    dc.state_writer_thread = std::thread([&dc]() {
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(dc.state_writer_mtx);
                dc.state_writer_cv.wait(lk, [&]() {
                    return dc.state_writer_has_work || dc.state_writer_stop.load(std::memory_order_acquire);
                });
                if (dc.state_writer_stop.load(std::memory_order_acquire) && !dc.state_writer_has_work) break;
                dc.state_writer_has_work = false;
            }
            (void)write_state_job_to_disk(dc.state_job);
            dc.state_writer_busy.store(false, std::memory_order_release);
        }
    });
#endif
}

void wait_state_writer_idle(DataDirCache& dc, uint32_t max_wait_ms = 2000u) {
    uint32_t waited = 0;
    while (dc.state_writer_busy.load(std::memory_order_acquire) && waited < max_wait_ms) {
#ifdef __vita__
        sceKernelDelayThread(5000u); // 5 ms
#else
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
        waited += 5u;
    }
}

bool stop_state_writer(DataDirCache& dc) {
    wait_state_writer_idle(dc, 1500u);
    dc.state_writer_stop.store(true, std::memory_order_release);
#ifdef __vita__
    bool joined = true;
    if (dc.state_writer_sema >= 0) {
        sceKernelSignalSema(dc.state_writer_sema, 1);
    }
    if (dc.state_writer_thid >= 0) {
        SceUInt timeout = 1000000u;
        if (sceKernelWaitThreadEnd(dc.state_writer_thid, nullptr, &timeout) >= 0) {
            sceKernelDeleteThread(dc.state_writer_thid);
        } else {
            joined = false;
        }
        dc.state_writer_thid = -1;
    }
    if (joined) {
        if (dc.state_writer_sema >= 0) {
            sceKernelDeleteSema(dc.state_writer_sema);
            dc.state_writer_sema = -1;
        }
        dc.state_writer_busy.store(false, std::memory_order_release);
        dc.state_job.raw_payload.clear();
    }
    return joined;
#else
    if (dc.state_writer_thread.joinable()) {
        {
            std::lock_guard<std::mutex> lk(dc.state_writer_mtx);
            dc.state_writer_stop.store(true, std::memory_order_release);
        }
        dc.state_writer_cv.notify_all();
        dc.state_writer_thread.join();
    }
    dc.state_writer_busy.store(false, std::memory_order_release);
    dc.state_job.raw_payload.clear();
    return true;
#endif
}

bool parse_and_verify_orss(const std::string& path, OrssHeader& out_hdr, std::vector<uint8_t>* out_raw) {
    std::vector<uint8_t> raw_file;
    if (!read_whole_file(path, raw_file)) return false;
    if (raw_file.size() < sizeof(OrssHeader)) return false;
    OrssHeader hdr{};
    std::memcpy(&hdr, raw_file.data(), sizeof(OrssHeader));
    if (std::memcmp(hdr.magic, "ORSS", 4) != 0) return false;
    if (hdr.version != kOrssVersion) return false;
    if (hdr.module_id > 3u) return false;
    const uint32_t expect_hcrc = crc32_calc(raw_file.data(), sizeof(OrssHeader) - 4u);
    if (hdr.header_crc32 != expect_hcrc) return false;
    if (hdr.raw_size == 0u || hdr.raw_size > 8u * 1024u * 1024u) return false;
    if (sizeof(OrssHeader) + hdr.comp_size != raw_file.size()) return false;
    const uint8_t* body = raw_file.data() + sizeof(OrssHeader);
    if (crc32_calc(body, hdr.comp_size) != hdr.payload_crc32) return false;
    if (out_raw) {
        if (hdr.flags & kOrssFlagCompressed) {
            if (!orss_decompress(body, hdr.comp_size, hdr.raw_size, *out_raw)) return false;
        } else {
            if (hdr.comp_size != hdr.raw_size) return false;
            out_raw->assign(body, body + hdr.comp_size);
        }
    }
    out_hdr = hdr;
    return true;
}

uint32_t read_resume_guard_seq(const std::string& state_dir) {
    std::vector<uint8_t> g;
    if (!read_whole_file(guard_path(state_dir), g, 64u) || g.size() < 4u) return 0u;
    return r32(g.data());
}

void write_resume_guard_seq(const std::string& state_dir, uint32_t seq_id) {
    uint8_t buf[4];
    w32(buf, seq_id);
    ensure_dir_exists(state_dir);
    (void)atomic_write_file(guard_path(state_dir), buf, sizeof(buf));
}
} // namespace

Machine::Machine() : ram(0x110000, 0), ems_storage_(static_cast<size_t>(kMaxEmsPages) * 16384u, 0) {
    ram_ptr_ = ram.data();
    dos_files_.fill(nullptr);
    ems_page_used_.fill(false);
    refresh_ems_ptrs();
}

Machine::~Machine() {
    bool all_joined = true;
    auto it = dir_cache_map().find(this);
    if (it != dir_cache_map().end()) {
        if (!stop_state_writer(it->second)) all_joined = false;
        if (!stop_or_dat_preload(it->second)) all_joined = false;
    }
    for (auto& f : dos_files_) {
        if (f) { std::fclose(f); f = nullptr; }
    }
    // Keep cache node alive until process exit if a background Vita I/O thread timed out
    if (all_joined) {
        dir_cache_map().erase(this);
    }
}

void Machine::refresh_ems_ptrs() {
    uint8_t* base = ems_storage_.data();
    for (int i = 0; i < 4; ++i) {
        const int phys = ems_window_[i];
        ems_slot_ptrs_[i] = (phys >= 0 && phys < kMaxEmsPages) ? (base + static_cast<size_t>(phys) * 16384u) : nullptr;
    }
}

void Machine::log_msg(const std::string& msg) const {
    if (host.log) host.log(msg);
    else std::fprintf(stderr, "[ORFD] %s\n", msg.c_str());
}

void Machine::register_module(const ModuleDescriptor& desc) {
    modules_[desc.module_id] = desc;
}

bool Machine::init_environment(const std::string& readonly_data_dir, const std::string& writable_save_dir) {
    data_dir = readonly_data_dir;
    save_dir = writable_save_dir;
    std::fill(ram.begin(), ram.end(), 0);
    std::fill(ems_storage_.begin(), ems_storage_.end(), 0);
    ems_page_used_.fill(false);
    for (auto& h : ems_handles_) { h.in_use = false; h.physical_pages.clear(); }
    ems_window_.fill(-1);
    refresh_ems_ptrs();
    vga.reset();

    // Close any previous DOS files
    for (auto& f : dos_files_) {
        if (f) { std::fclose(f); f = nullptr; }
    }

    // 1. Scan data_dir once to avoid repeated failed VitaFS probes for optional *.GEM overrides
    DataDirCache& dc = dir_cache(this);
    scan_data_dir(data_dir, dc);

    // Open OR.DAT and build APPARE.EXE's exact index block at 0000:03FE -> kOrIndexSeg
    auto find_file = [&](const std::string& upper, const std::string& lower) -> std::string {
        if (dc.scanned) {
            auto it = dc.files.find(upper);
            if (it != dc.files.end()) return it->second;
            return "";
        }
        std::string p1 = data_dir + "/" + upper;
        if (std::FILE* f = std::fopen(p1.c_str(), "rb")) { std::fclose(f); return p1; }
        std::string p2 = data_dir + "/" + lower;
        if (std::FILE* f = std::fopen(p2.c_str(), "rb")) { std::fclose(f); return p2; }
        return "";
    };

    or_dat_path_ = find_file("OR.DAT", "or.dat");
    if (or_dat_path_.empty()) {
        log_msg("ERROR: OR.DAT not found in " + data_dir);
        return false;
    }
    std::FILE* orf = std::fopen(or_dat_path_.c_str(), "rb");
    if (!orf) {
        log_msg("ERROR: failed to open " + or_dat_path_);
        return false;
    }
    std::setvbuf(orf, nullptr, _IOFBF, 262144);
    dos_files_[or_dat_dos_handle_] = orf;

    uint8_t ptr_buf[4]{};
    if (std::fread(ptr_buf, 1, 4, orf) != 4) return false;
    const uint32_t dir_off = r32(ptr_buf);
    if (std::fseek(orf, 0, SEEK_END) != 0) return false;
    const uint32_t file_size = static_cast<uint32_t>(std::ftell(orf));
    if (dir_off >= file_size || ((file_size - dir_off) % 16) != 0) {
        log_msg("ERROR: malformed OR.DAT directory offset");
        return false;
    }
    const uint32_t dir_size = file_size - dir_off;
    const uint16_t entry_count = static_cast<uint16_t>(dir_size / 16);

    std::vector<uint8_t> dir_raw(dir_size);
    std::fseek(orf, static_cast<long>(dir_off), SEEK_SET);
    if (std::fread(dir_raw.data(), 1, dir_size, orf) != dir_size) return false;

    // Populate in-RAM index table at kOrIndexSeg matching APPARE.EXE 0x39d..0x41e
    const uint32_t idx_base = static_cast<uint32_t>(kOrIndexSeg) << 4;
    w16(&ram[idx_base + 0], static_cast<uint16_t>(or_dat_dos_handle_));
    w16(&ram[idx_base + 2], entry_count);
    std::memcpy(&ram[idx_base + 4], dir_raw.data(), dir_size);
    const uint32_t sentinel_off = static_cast<uint32_t>(entry_count + 1) << 4;
    w32(&ram[idx_base + sentinel_off], file_size);
    w16(&ram[0x03FE], kOrIndexSeg);

    // Also build fast C++ lookup map for HAL / clean-room modules
    or_index_.clear();
    for (uint16_t i = 0; i < entry_count; ++i) {
        const uint8_t* rec = dir_raw.data() + i * 16;
        const uint32_t off = r32(rec + 12);
        const uint32_t next_off = (i + 1 < entry_count) ? r32(dir_raw.data() + (i + 1) * 16 + 12) : dir_off;
        const uint32_t sz = (next_off >= off) ? (next_off - off) : 0;
        std::string name = upper_trim_83(reinterpret_cast<const char*>(rec));
        or_index_[name] = {off, sz};
    }

    // Reset OR.DAT handle 5 cursor to 0 before boot asset loads
    std::fseek(orf, 0, SEEK_SET);
    dc.or_dat_pos = 0;
    dc.module_images.clear();
    stop_or_dat_preload(dc);

    // 2. Preload CFONT.FNT into EMS (26 pages = 425,984 bytes -> 0000:03FC)
    std::vector<uint8_t> font_data;
    if (!read_or_dat_entry("CFONT.FNT", font_data)) {
        log_msg("ERROR: CFONT.FNT missing from OR.DAT");
        return false;
    }
    const int font_pages = static_cast<int>((font_data.size() + 16383) / 16384);
    font_ems_handle_ = ems_alloc_pages(std::max(26, font_pages));
    if (font_ems_handle_ < 0) return false;
    for (int p = 0; p < font_pages; ++p) {
        const size_t src_off = static_cast<size_t>(p) * 16384;
        const size_t n = std::min<size_t>(16384, font_data.size() - src_off);
        std::memcpy(ems_handle_page_ptr(font_ems_handle_, p), font_data.data() + src_off, n);
    }
    w16(&ram[0x03FC], static_cast<uint16_t>(font_ems_handle_));

    // 3. Preload WAV1..4.DAT into EMS (60 pages -> 0000:03F2) & copy 400B offset table -> 0000:03F0
    wav_ems_handle_ = ems_alloc_pages(60);
    wav_flat_copy_.assign(60u * 16384u, 0);
    int wav_page = 0;
    for (int w = 1; w <= 4; ++w) {
        std::vector<uint8_t> wbuf;
        std::string wname = "WAV" + std::to_string(w) + ".DAT";
        if (read_or_dat_entry(wname, wbuf)) {
            const size_t dst_off = static_cast<size_t>(wav_page) * 16384;
            const size_t copy_len = std::min(wbuf.size(), wav_flat_copy_.size() - dst_off);
            std::memcpy(wav_flat_copy_.data() + dst_off, wbuf.data(), copy_len);
            for (int lp = 0; lp < 16 && wav_page < 60; ++lp) {
                const size_t off = static_cast<size_t>(lp) * 16384;
                if (off < wbuf.size()) {
                    const size_t n = std::min<size_t>(16384, wbuf.size() - off);
                    std::memcpy(ems_handle_page_ptr(wav_ems_handle_, wav_page), wbuf.data() + off, n);
                }
                ++wav_page;
            }
        }
    }
    // Copy first 0x190 (400) bytes of WAV1.DAT into kWavTableSeg:0000
    std::memcpy(&ram[static_cast<uint32_t>(kWavTableSeg) << 4], wav_flat_copy_.data(), 0x190);
    w16(&ram[0x03F0], kWavTableSeg);
    w16(&ram[0x03F2], static_cast<uint16_t>(wav_ems_handle_));
    ram[0x03F4] = 0x00; // SB + WAV EMS active!
    ram[0x03F5] = 0xAA; // APPARE magic signature!
    audio.attach_wav_bank(wav_flat_copy_.data(), wav_flat_copy_.size());

    // Launch async Core-2 preload of 25 MB OR.DAT AFTER 1.4 MB boot assets (zero SD bus contention!)
    start_or_dat_preload(dc, or_dat_path_, file_size, deterministic_mode);
    log_msg("OR.DAT async Core-2 preload started (" + std::to_string(file_size / (1024u * 1024u)) + " MB)");

    // 4. Open BGM audio backend (prefer compact ORFD_BGM.ADP, fallback to ORFD.cue + ORFD.bin)
    std::string adp = find_file("ORFD_BGM.ADP", "orfd_bgm.adp");
    if (!adp.empty() && audio.open_adp_pack(adp)) {
        log_msg("Audio BGM: loaded compact IMA-ADPCM pack " + adp);
    } else {
        std::string cue = find_file("ORFD.CUE", "ORFD.cue");
        if (cue.empty()) cue = find_file("orfd.cue", "ORFD.cue");
        std::string bin = find_file("ORFD.BIN", "ORFD.bin");
        if (bin.empty()) bin = find_file("orfd.bin", "ORFD.bin");
        if (!cue.empty() && !bin.empty() && audio.open_cue_bin(cue, bin)) {
            log_msg("Audio BGM: streaming Red Book CD-DA from " + bin);
        } else {
            log_msg("Audio BGM: no ORFD_BGM.ADP or ORFD.cue/bin found (running silent BGM)");
        }
    }

    // 5. Initialize 3,048-byte (0xBE8) shared game state at 0060:0000 matching APPARE.EXE 0x74e..0x7b6
    w16(&ram[0x03F8], 0x0000);
    w16(&ram[0x03FA], kStateSeg);
    uint8_t* st = shared_state();
    std::memset(st, 0, 0xBE8);
    // +0x400 section initial defaults from APPARE.EXE
    w16(st + 0x400 + 0x02C, 0x0001);
    w16(st + 0x400 + 0x02E, 0x0083);
    w16(st + 0x400 + 0x13A, 0x0077);
    w16(st + 0x400 + 0x13C, 0x008D);
    w16(st + 0x400 + 0x546, 0x0003);
    w16(st + 0x400 + 0x5E8, 0x0001);
    w16(st + 0x400 + 0x6D6, 0x0001);
    // +0xBBA module control block
    w16(st + 0xBBA + 0x18, 0xFFFF);
    w16(st + 0xBBA + 0x1C, 0x0006); // Start at ORTITLE.DAT
    w16(st + 0xBBA + 0x1E, 0x0001);

    // Clear keyboard state
    w16(&ram[0x03EE], 0);
    w16(&ram[0x03F6], 0);
    prev_held_keys_ = 0;

    return true;
}

bool Machine::read_or_dat_entry(const std::string& name, std::vector<uint8_t>& out) const {
    const std::string key = normalize_name(name);
    auto it = or_index_.find(key);
    if (it == or_index_.end()) return false;
    const uint32_t off = it->second.first;
    const uint32_t sz  = it->second.second;
    const DataDirCache& dc = dir_cache(this);
    if (dc.or_dat_ready.load(std::memory_order_acquire) && static_cast<size_t>(off) + sz <= dc.or_dat_mem.size()) {
        out.resize(sz);
        std::memcpy(out.data(), dc.or_dat_mem.data() + off, sz);
        return true;
    }
#ifdef __vita__
    SceUID fd = sceIoOpen(or_dat_path_.c_str(), SCE_O_RDONLY, 0);
    if (fd < 0) return false;
    out.resize(sz);
    sceIoLseek(fd, static_cast<SceOff>(off), SCE_SEEK_SET);
    uint32_t total = 0;
    while (total < sz) {
        const int got = sceIoRead(fd, out.data() + total, static_cast<SceSize>(sz - total));
        if (got <= 0) break;
        total += static_cast<uint32_t>(got);
    }
    sceIoClose(fd);
    return total == sz;
#else
    std::FILE* f = std::fopen(or_dat_path_.c_str(), "rb");
    if (!f) return false;
    out.resize(sz);
    std::fseek(f, static_cast<long>(off), SEEK_SET);
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    return got == out.size();
#endif
}

uint16_t Machine::next_module_id() const {
    return r16(shared_state() + 0xBBA + 0x1C);
}

void Machine::set_next_module_id(uint16_t id) {
    w16(shared_state() + 0xBBA + 0x1C, id);
}

bool Machine::load_mz_image(const std::string& dat_filename) {
    DataDirCache& dc = dir_cache(this);
    const std::string up_key = normalize_name(dat_filename);
    auto cached = dc.module_images.find(up_key);
    const std::vector<uint8_t>* raw_ptr = nullptr;
    if (cached != dc.module_images.end()) {
        raw_ptr = &cached->second;
    } else {
        std::string path;
        if (dc.scanned) {
            auto it = dc.files.find(up_key);
            if (it != dc.files.end()) path = it->second;
        }
        if (path.empty()) {
            std::string p1 = data_dir + "/" + dat_filename;
            if (std::FILE* f = std::fopen(p1.c_str(), "rb")) { std::fclose(f); path = p1; }
            else {
                std::string lo = dat_filename;
                for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                std::string p2 = data_dir + "/" + lo;
                if (std::FILE* f2 = std::fopen(p2.c_str(), "rb")) { std::fclose(f2); path = p2; }
            }
        }
        if (path.empty()) {
            log_msg("ERROR: module image not found: " + dat_filename);
            return false;
        }
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        const long fsz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (fsz < 32) { std::fclose(f); return false; }
        std::vector<uint8_t> loaded(static_cast<size_t>(fsz));
        if (std::fread(loaded.data(), 1, loaded.size(), f) != loaded.size()) { std::fclose(f); return false; }
        std::fclose(f);
        raw_ptr = &dc.module_images.emplace(up_key, std::move(loaded)).first->second;
    }
    const std::vector<uint8_t>& raw = *raw_ptr;

    if (raw[0] != 'M' || raw[1] != 'Z') {
        log_msg("ERROR: invalid MZ magic in " + dat_filename);
        return false;
    }
    const uint16_t e_cblp    = r16(&raw[2]);
    const uint16_t e_cp      = r16(&raw[4]);
    const uint16_t e_crlc    = r16(&raw[6]);
    const uint16_t e_cparhdr = r16(&raw[8]);
    const uint16_t e_minalloc= r16(&raw[10]);
    const uint16_t e_ss      = r16(&raw[14]);
    const uint16_t e_sp      = r16(&raw[16]);
    const uint16_t e_ip      = r16(&raw[20]);
    const uint16_t e_cs      = r16(&raw[22]);
    const uint16_t e_lfarlc  = r16(&raw[24]);

    const uint32_t hdr_bytes = static_cast<uint32_t>(e_cparhdr) * 16u;
    uint32_t total_image_bytes = static_cast<uint32_t>(e_cp) * 512u;
    if (e_cblp != 0 && total_image_bytes >= 512u) total_image_bytes -= (512u - e_cblp);
    if (total_image_bytes > raw.size()) total_image_bytes = static_cast<uint32_t>(raw.size());
    const uint32_t body_bytes = total_image_bytes - hdr_bytes;

    // Clear module RAM region 0x0FF00..0x9FFFF
    std::memset(&ram[static_cast<uint32_t>(kPspSeg) << 4], 0, 0xA0000u - (static_cast<uint32_t>(kPspSeg) << 4));

    // Minimal DOS PSP at kPspSeg
    const uint32_t psp_lin = static_cast<uint32_t>(kPspSeg) << 4;
    ram[psp_lin + 0] = 0xCD;
    ram[psp_lin + 1] = 0x20;
    w16(&ram[psp_lin + 2], kHeapTopSeg);

    const uint32_t load_lin = static_cast<uint32_t>(kLoadSeg) << 4;
    std::memcpy(&ram[load_lin], raw.data() + hdr_bytes, body_bytes);

    // Apply MZ segment relocations
    for (uint16_t i = 0; i < e_crlc; ++i) {
        const uint32_t roff = e_lfarlc + static_cast<uint32_t>(i) * 4u;
        const uint16_t off = r16(&raw[roff]);
        const uint16_t seg = r16(&raw[roff + 2]);
        const uint32_t target_lin = load_lin + (static_cast<uint32_t>(seg) << 4) + off;
        const uint16_t cur = r16(&ram[target_lin]);
        w16(&ram[target_lin], static_cast<uint16_t>(cur + kLoadSeg));
    }

    // Setup CPU registers per DOS EXEC convention
    cpu = CpuState{};
    cpu.cs = static_cast<uint16_t>(kLoadSeg + e_cs);
    cpu.ip = e_ip;
    cpu.ss = static_cast<uint16_t>(kLoadSeg + e_ss);
    cpu.set_sp(e_sp);
    cpu.ds = kPspSeg;
    cpu.es = kPspSeg;
    cpu.iflag = true;

    // Initial DOS memory block covers PSP..kHeapTopSeg (module shrinks it via INT 21h AH=4Ah)
    const uint32_t img_paras = (body_bytes + 15u) / 16u + e_minalloc + 16u;
    active_image_end_seg = kLoadSeg + img_paras;
    heap_blocks_.clear();
    heap_blocks_.push_back({kPspSeg, static_cast<uint16_t>(kHeapTopSeg - kPspSeg), true});

    // Clear module-local timers & SFX callbacks
    for (auto& t : timers_) t = TimerSlot{};
    sfx_cb_cs_ = sfx_cb_ip_ = 0;
    dta_seg_ = kPspSeg;
    dta_off_ = 0x0080;
    active_module_fingerprint_ = crc32_calc(raw.data(), raw.size());

    return true;
}

uint32_t Machine::compute_module_fingerprint(const std::string& dat_filename) {
    DataDirCache& dc = dir_cache(this);
    const std::string up_key = normalize_name(dat_filename);
    auto cached = dc.module_images.find(up_key);
    if (cached != dc.module_images.end()) {
        return crc32_calc(cached->second.data(), cached->second.size());
    }
    std::string path;
    if (dc.scanned) {
        auto it = dc.files.find(up_key);
        if (it != dc.files.end()) path = it->second;
    }
    if (path.empty()) {
        std::string p1 = data_dir + "/" + dat_filename;
        if (std::FILE* f = std::fopen(p1.c_str(), "rb")) { std::fclose(f); path = p1; }
        else {
            std::string lo = dat_filename;
            for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            std::string p2 = data_dir + "/" + lo;
            if (std::FILE* f2 = std::fopen(p2.c_str(), "rb")) { std::fclose(f2); path = p2; }
        }
    }
    if (path.empty()) return 0u;
    std::vector<uint8_t> raw;
    if (!read_whole_file(path, raw, 2u * 1024u * 1024u)) return 0u;
    const uint32_t fp = crc32_calc(raw.data(), raw.size());
    dc.module_images.emplace(up_key, std::move(raw));
    return fp;
}

void Machine::configure_instant_save(const std::string& dir, bool enabled, uint32_t auto_interval_sec) {
    state_dir = dir;
    instant_save_enabled = enabled;
    auto_save_interval_us_ = static_cast<uint64_t>(auto_interval_sec) * 1000000ull;
    if (!state_dir.empty()) {
        ensure_dir_exists(state_dir);
        // Pick up highest existing seq_id so new saves always supersede old A/B slots
        OrssHeader ha{}, hb{};
        uint32_t max_seq = snapshot_seq_;
        if (parse_and_verify_orss(state_dir + "/auto_a.orss", ha, nullptr)) {
            if (ha.seq_id > max_seq) max_seq = ha.seq_id;
        }
        if (parse_and_verify_orss(state_dir + "/auto_b.orss", hb, nullptr)) {
            if (hb.seq_id > max_seq) max_seq = hb.seq_id;
        }
        snapshot_seq_ = max_seq;
        ensure_state_writer_started(dir_cache(this));
    }
}

bool Machine::can_capture_instant_save_now() const {
    if (state_dir.empty() || !active_module || active_module->is_clean_room) return false;
    if (active_module->module_id < 0 || active_module->module_id > 3) return false;
    if (in_timer_cb_ || cpu.halt_module) return false;
    // Never snapshot mid-open of a dynamic DOS file handle (6..63); defer by 1 frame!
    for (size_t h = 6; h < dos_files_.size(); ++h) {
        if (dos_files_[h] != nullptr) return false;
    }
    return true;
}

void Machine::request_instant_save(bool sync_flush) {
    if (!instant_save_enabled || state_dir.empty()) return;
    snapshot_pending_ = true;
    if (sync_flush) snapshot_sync_ = true;
    yield_budget = yield_interval; // Wake next clean poll_yield_at(cs, ip) with ZERO hot-path cost!
}

void Machine::request_return_to_title() {
    return_to_title_requested = true;
    snapshot_pending_ = false;
    quit_after_snapshot_ = false;
    yield_budget = yield_interval;
}

void Machine::flush_pending_instant_save() {
    auto it = dir_cache_map().find(this);
    if (it != dir_cache_map().end()) {
        wait_state_writer_idle(it->second, 2000u);
    }
}

void Machine::clear_instant_save_states() {
    flush_pending_instant_save();
    if (state_dir.empty()) return;
    remove_file_quiet(state_dir + "/auto_a.orss");
    remove_file_quiet(state_dir + "/auto_b.orss");
    remove_file_quiet(state_dir + "/auto_a.orss.tmp");
    remove_file_quiet(state_dir + "/auto_b.orss.tmp");
    remove_file_quiet(guard_path(state_dir));
    resume_guard_ticks_ = 0;
}

bool Machine::has_valid_instant_save() const {
    if (state_dir.empty()) return false;
    OrssHeader h{};
    return parse_and_verify_orss(state_dir + "/auto_a.orss", h, nullptr) ||
           parse_and_verify_orss(state_dir + "/auto_b.orss", h, nullptr);
}

bool Machine::capture_and_dispatch_snapshot(uint16_t resume_cs, uint16_t resume_ip, bool sync_flush) {
    if (!can_capture_instant_save_now()) return false;
    DataDirCache& dc = dir_cache(this);
    if (!sync_flush && dc.state_writer_busy.load(std::memory_order_acquire)) {
        // Core-2 writer is still flushing previous save; skip without stalling Core 0!
        return false;
    }
    if (sync_flush) {
        wait_state_writer_idle(dc, 2000u);
    }

    // Identify static boot-constant EMS pages (CFONT.FNT + WAV1..4.DAT) to exclude ~1.38 MiB of static data
    std::array<bool, kMaxEmsPages> is_static_page{};
    auto mark_handle_static = [&](int h) {
        if (h > 0 && h < kMaxEmsHandles && ems_handles_[h].in_use) {
            for (int p : ems_handles_[h].physical_pages) {
                if (p >= 0 && p < kMaxEmsPages) is_static_page[p] = true;
            }
        }
    };
    mark_handle_static(font_ems_handle_);
    mark_handle_static(wav_ems_handle_);

    uint32_t dyn_page_count = 0;
    for (int p = 0; p < kMaxEmsPages; ++p) {
        if (ems_page_used_[p] && !is_static_page[p]) ++dyn_page_count;
    }

    // Serialize complete deterministic guest machine state into flat byte buffer (< 2 ms memcpy on Vita!)
    std::vector<uint8_t> raw;
    raw.reserve(0xA0000u + sizeof(VgaDevice::Snapshot) + static_cast<size_t>(dyn_page_count) * 16386u + 4096u);
    auto append_bytes = [&](const void* p, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(p);
        raw.insert(raw.end(), b, b + n);
    };
    auto append_u16 = [&](uint16_t v) { uint8_t b[2]; w16(b, v); append_bytes(b, 2); };
    auto append_u32 = [&](uint32_t v) { uint8_t b[4]; w32(b, v); append_bytes(b, 4); };
    auto append_u64 = [&](uint64_t v) { append_u32(static_cast<uint32_t>(v)); append_u32(static_cast<uint32_t>(v >> 32)); };

    // 1. CPU state with exact clean instruction-boundary resume point (resume_cs:resume_ip)
    CpuState snap_cpu = cpu;
    snap_cpu.cs = resume_cs;
    snap_cpu.ip = resume_ip;
    snap_cpu.halt_module = false;
    snap_cpu.dispatch_redirect = false;
    append_u32(snap_cpu.eax); append_u32(snap_cpu.ecx); append_u32(snap_cpu.edx); append_u32(snap_cpu.ebx);
    append_u32(snap_cpu.esp); append_u32(snap_cpu.ebp); append_u32(snap_cpu.esi); append_u32(snap_cpu.edi);
    append_u16(snap_cpu.es); append_u16(snap_cpu.cs); append_u16(snap_cpu.ss);
    append_u16(snap_cpu.ds); append_u16(snap_cpu.fs); append_u16(snap_cpu.gs);
    append_u16(snap_cpu.ip);
    append_u16(snap_cpu.pack_flags());
    append_u16(snap_cpu.exit_code);

    // 2. HAL scalars, timers, EMS windows, DOS heap blocks, audio BGM track
    append_u32(active_image_end_seg);
    append_u64(virtual_tick_count);
    append_u32(dc.or_dat_pos);
    append_u16(dta_seg_);
    append_u16(dta_off_);
    append_u16(sfx_cb_cs_);
    append_u16(sfx_cb_ip_);
    append_u32(static_cast<uint32_t>(audio.current_track()));
    for (int i = 0; i < 8; ++i) {
        uint8_t act = timers_[i].active ? 1u : 0u;
        append_bytes(&act, 1);
        append_u16(timers_[i].cs);
        append_u16(timers_[i].ip);
        append_u16(timers_[i].freq_hz);
        append_u32(timers_[i].accum);
    }
    for (int i = 0; i < 4; ++i) append_u32(static_cast<uint32_t>(ems_window_[i]));
    for (int i = 0; i < 4; ++i) append_u32(static_cast<uint32_t>(ems_saved_window_[i]));

    append_u32(static_cast<uint32_t>(heap_blocks_.size()));
    for (const auto& hb : heap_blocks_) {
        append_u16(hb.seg);
        append_u16(hb.paragraphs);
        uint8_t al = hb.allocated ? 1u : 0u;
        append_bytes(&al, 1);
    }

    // 3. Conventional RAM (640 KiB: 0x00000..0x9FFFF)
    append_bytes(ram.data(), 0xA0000u);

    // 4. Dynamic EMS handles & dynamic physical pages (excluding static CFONT/WAV)
    append_u16(static_cast<uint16_t>(font_ems_handle_));
    append_u16(static_cast<uint16_t>(wav_ems_handle_));
    uint8_t used_bits[kMaxEmsPages];
    for (int p = 0; p < kMaxEmsPages; ++p) used_bits[p] = ems_page_used_[p] ? 1u : 0u;
    append_bytes(used_bits, kMaxEmsPages);

    for (int h = 0; h < kMaxEmsHandles; ++h) {
        const bool skip = (h == font_ems_handle_ || h == wav_ems_handle_);
        const uint8_t in_use = (!skip && ems_handles_[h].in_use) ? 1u : 0u;
        append_bytes(&in_use, 1);
        if (in_use) {
            const uint16_t np = static_cast<uint16_t>(ems_handles_[h].physical_pages.size());
            append_u16(np);
            for (int p : ems_handles_[h].physical_pages) {
                append_u16(static_cast<uint16_t>(p));
            }
        }
    }
    append_u32(dyn_page_count);
    for (int p = 0; p < kMaxEmsPages; ++p) {
        if (ems_page_used_[p] && !is_static_page[p]) {
            append_u16(static_cast<uint16_t>(p));
            append_bytes(ems_storage_.data() + static_cast<size_t>(p) * 16384u, 16384u);
        }
    }

    // 5. Complete VGA Mode 12h state (256 KiB 4-plane VRAM + registers + DAC)
    // Copy through a properly aligned object (vga_off may be odd-aligned on ARM32!)
    {
        auto vga_snap = std::make_unique<VgaDevice::Snapshot>();
        vga.export_snapshot(*vga_snap);
        append_bytes(vga_snap.get(), sizeof(VgaDevice::Snapshot));
    }

    const uint64_t now = host.now_us ? host.now_us() : 0;
    const uint32_t next_seq = ++snapshot_seq_;
    last_autosave_us_ = now;
    last_autosave_tick_ = virtual_tick_count;

    DataDirCache::PendingStateJob job;
    job.state_dir = state_dir;
    job.seq_id = next_seq;
    job.module_id = static_cast<uint32_t>(active_module->module_id);
    job.module_fingerprint = active_module_fingerprint_;
    job.timestamp_us = now;
    job.raw_payload = std::move(raw);

    bool ok = false;
    if (sync_flush) {
        ok = write_state_job_to_disk(job);
    } else {
        ensure_state_writer_started(dc);
#ifdef __vita__
        if (dc.state_writer_thid >= 0 && dc.state_writer_sema >= 0) {
            dc.state_job = std::move(job);
            dc.state_writer_busy.store(true, std::memory_order_release);
            sceKernelSignalSema(dc.state_writer_sema, 1);
            ok = true;
        } else {
            ok = write_state_job_to_disk(job);
        }
#else
        if (dc.state_writer_thread.joinable()) {
            {
                std::lock_guard<std::mutex> lk(dc.state_writer_mtx);
                dc.state_job = std::move(job);
                dc.state_writer_busy.store(true, std::memory_order_release);
                dc.state_writer_has_work = true;
            }
            dc.state_writer_cv.notify_one();
            ok = true;
        } else {
            ok = write_state_job_to_disk(job);
        }
#endif
    }
    if (ok) {
        ++instant_save_count_;
        if (host.on_state_event) host.on_state_event("saved");
    }
    return ok;
}

bool Machine::try_restore_latest_instant_save() {
    if (!instant_save_enabled || state_dir.empty()) return false;
    flush_pending_instant_save();

    struct Candidate {
        std::string path;
        OrssHeader hdr;
    };
    std::vector<Candidate> cands;
    for (const char* fn : {"/auto_a.orss", "/auto_b.orss"}) {
        const std::string p = state_dir + fn;
        OrssHeader h{};
        if (parse_and_verify_orss(p, h, nullptr)) {
            cands.push_back({p, h});
        }
    }
    if (cands.empty()) {
        remove_file_quiet(guard_path(state_dir));
        return false;
    }
    std::sort(cands.begin(), cands.end(), [](const Candidate& a, const Candidate& b) {
        return a.hdr.seq_id > b.hdr.seq_id;
    });

    const uint32_t bad_seq = read_resume_guard_seq(state_dir);
    for (const auto& cand : cands) {
        if (bad_seq != 0u && cand.hdr.seq_id == bad_seq) {
            log_msg("Boot-loop guard skipped instant save seq=" + std::to_string(bad_seq));
            continue;
        }
        auto mod_it = modules_.find(static_cast<int>(cand.hdr.module_id));
        if (mod_it == modules_.end() || mod_it->second.is_clean_room || !mod_it->second.entry) {
            continue;
        }
        const uint32_t cur_fp = compute_module_fingerprint(mod_it->second.dat_filename);
        if (cur_fp == 0u || cur_fp != cand.hdr.module_fingerprint) {
            log_msg("Skipping instant save seq=" + std::to_string(cand.hdr.seq_id) + " (module fingerprint mismatch)");
            continue;
        }

        OrssHeader hdr{};
        std::vector<uint8_t> raw;
        if (!parse_and_verify_orss(cand.path, hdr, &raw)) continue;

        size_t pos = 0;
        auto need = [&](size_t n) -> bool { return pos + n <= raw.size(); };
        auto read_u8 = [&](uint8_t& out) -> bool { if (!need(1)) return false; out = raw[pos++]; return true; };
        auto read_u16 = [&](uint16_t& out) -> bool { if (!need(2)) return false; out = r16(raw.data() + pos); pos += 2; return true; };
        auto read_u32 = [&](uint32_t& out) -> bool { if (!need(4)) return false; out = r32(raw.data() + pos); pos += 4; return true; };
        auto read_u64 = [&](uint64_t& out) -> bool {
            uint32_t lo = 0, hi = 0;
            if (!read_u32(lo) || !read_u32(hi)) return false;
            out = static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
            return true;
        };

        // 1. Parse CPU state
        CpuState new_cpu{};
        uint16_t flags_packed = 0;
        if (!read_u32(new_cpu.eax) || !read_u32(new_cpu.ecx) || !read_u32(new_cpu.edx) || !read_u32(new_cpu.ebx) ||
            !read_u32(new_cpu.esp) || !read_u32(new_cpu.ebp) || !read_u32(new_cpu.esi) || !read_u32(new_cpu.edi) ||
            !read_u16(new_cpu.es) || !read_u16(new_cpu.cs) || !read_u16(new_cpu.ss) ||
            !read_u16(new_cpu.ds) || !read_u16(new_cpu.fs) || !read_u16(new_cpu.gs) ||
            !read_u16(new_cpu.ip) || !read_u16(flags_packed) || !read_u16(new_cpu.exit_code)) {
            continue;
        }
        new_cpu.unpack_flags(flags_packed);
        new_cpu.halt_module = false;
        new_cpu.dispatch_redirect = false;

        // 2. Parse HAL scalars, timers, EMS windows, heap blocks
        uint32_t new_img_end = 0, new_or_pos = 0, bgm_track_u32 = 0;
        uint64_t new_vtick = 0;
        uint16_t new_dta_seg = 0, new_dta_off = 0, new_sfx_cs = 0, new_sfx_ip = 0;
        if (!read_u32(new_img_end) || !read_u64(new_vtick) || !read_u32(new_or_pos) ||
            !read_u16(new_dta_seg) || !read_u16(new_dta_off) ||
            !read_u16(new_sfx_cs) || !read_u16(new_sfx_ip) || !read_u32(bgm_track_u32)) {
            continue;
        }
        std::array<TimerSlot, 8> new_timers{};
        bool ok = true;
        for (int i = 0; i < 8; ++i) {
            uint8_t act = 0;
            if (!read_u8(act) || !read_u16(new_timers[i].cs) || !read_u16(new_timers[i].ip) ||
                !read_u16(new_timers[i].freq_hz) || !read_u32(new_timers[i].accum)) { ok = false; break; }
            new_timers[i].active = (act != 0);
        }
        if (!ok) continue;

        std::array<int, 4> new_ems_win{}, new_ems_saved{};
        for (int i = 0; i < 4; ++i) {
            uint32_t v = 0; if (!read_u32(v)) { ok = false; break; }
            const int32_t sv = static_cast<int32_t>(v);
            if (sv < -1 || sv >= kMaxEmsPages) { ok = false; break; }
            new_ems_win[i] = sv;
        }
        for (int i = 0; i < 4 && ok; ++i) {
            uint32_t v = 0; if (!read_u32(v)) { ok = false; break; }
            const int32_t sv = static_cast<int32_t>(v);
            if (sv < -1 || sv >= kMaxEmsPages) { ok = false; break; }
            new_ems_saved[i] = sv;
        }
        uint32_t heap_cnt = 0;
        if (!ok || !read_u32(heap_cnt) || heap_cnt > 1024u) continue;
        std::vector<DosHeapBlock> new_heap(heap_cnt);
        for (uint32_t i = 0; i < heap_cnt; ++i) {
            uint8_t al = 0;
            if (!read_u16(new_heap[i].seg) || !read_u16(new_heap[i].paragraphs) || !read_u8(al)) { ok = false; break; }
            new_heap[i].allocated = (al != 0);
        }
        if (!ok) continue;

        // 3. Verify RAM + EMS + VGA bounds before mutating live Machine state
        if (!need(0xA0000u)) continue;
        const size_t ram_off = pos;
        pos += 0xA0000u;

        uint16_t saved_font_h = 0, saved_wav_h = 0;
        if (!read_u16(saved_font_h) || !read_u16(saved_wav_h)) continue;
        if (static_cast<int>(saved_font_h) != font_ems_handle_ || static_cast<int>(saved_wav_h) != wav_ems_handle_) {
            continue;
        }
        if (!need(kMaxEmsPages)) continue;
        const size_t used_off = pos;
        pos += kMaxEmsPages;

        std::array<EmsHandle, kMaxEmsHandles> new_handles{};
        for (int h = 0; h < kMaxEmsHandles; ++h) {
            uint8_t in_use = 0;
            if (!read_u8(in_use)) { ok = false; break; }
            if (in_use) {
                uint16_t np = 0;
                if (!read_u16(np) || np > kMaxEmsPages) { ok = false; break; }
                new_handles[h].in_use = true;
                new_handles[h].physical_pages.resize(np);
                for (uint16_t j = 0; j < np; ++j) {
                    uint16_t p = 0;
                    if (!read_u16(p) || p >= kMaxEmsPages) { ok = false; break; }
                    new_handles[h].physical_pages[j] = static_cast<int>(p);
                }
                if (!ok) break;
            }
        }
        if (!ok) continue;

        uint32_t dyn_pages = 0;
        if (!read_u32(dyn_pages) || dyn_pages > static_cast<uint32_t>(kMaxEmsPages)) continue;
        const size_t pages_off = pos;
        if (!need(static_cast<size_t>(dyn_pages) * (2u + 16384u) + sizeof(VgaDevice::Snapshot))) continue;
        pos += static_cast<size_t>(dyn_pages) * (2u + 16384u);
        const size_t vga_off = pos;
        pos += sizeof(VgaDevice::Snapshot);
        if (pos != raw.size()) continue;

        // Validate every dynamic physical page index before committing
        std::array<bool, kMaxEmsPages> is_static_page{};
        auto mark_static = [&](int h) {
            if (h > 0 && h < kMaxEmsHandles && ems_handles_[h].in_use) {
                for (int p : ems_handles_[h].physical_pages) {
                    if (p >= 0 && p < kMaxEmsPages) is_static_page[p] = true;
                }
            }
        };
        mark_static(font_ems_handle_);
        mark_static(wav_ems_handle_);
        for (uint32_t i = 0; i < dyn_pages; ++i) {
            const uint16_t p = r16(raw.data() + pages_off + static_cast<size_t>(i) * 16386u);
            if (p >= kMaxEmsPages || is_static_page[p]) { ok = false; break; }
        }
        if (!ok) continue;

        // Commit full machine state atomically!
        close_module_files();
        cpu = new_cpu;
        active_image_end_seg = new_img_end;
        virtual_tick_count = new_vtick;
        dta_seg_ = new_dta_seg;
        dta_off_ = new_dta_off;
        sfx_cb_cs_ = new_sfx_cs;
        sfx_cb_ip_ = new_sfx_ip;
        timers_ = new_timers;
        ems_window_ = new_ems_win;
        ems_saved_window_ = new_ems_saved;
        heap_blocks_ = std::move(new_heap);
        std::memcpy(ram.data(), raw.data() + ram_off, 0xA0000u);

        // Clear any stale key bits latched in RAM at snapshot time so player doesn't ghost-walk on boot!
        w16(&ram[0x03EE], 0);
        w16(&ram[0x03F6], 0);

        // Restore dynamic EMS handles & pages while preserving static CFONT/WAV handles
        for (int p = 0; p < kMaxEmsPages; ++p) {
            if (!is_static_page[p]) {
                ems_page_used_[p] = (raw[used_off + p] != 0);
            }
        }
        for (int h = 0; h < kMaxEmsHandles; ++h) {
            if (h == font_ems_handle_ || h == wav_ems_handle_) continue;
            ems_handles_[h] = std::move(new_handles[h]);
        }
        for (uint32_t i = 0; i < dyn_pages; ++i) {
            const uint8_t* rec = raw.data() + pages_off + static_cast<size_t>(i) * 16386u;
            const uint16_t p = r16(rec);
            std::memcpy(ems_storage_.data() + static_cast<size_t>(p) * 16384u, rec + 2, 16384u);
            ems_page_used_[p] = true;
        }
        refresh_ems_ptrs();

        // Restore OR.DAT persistent handle seek position
        DataDirCache& dc = dir_cache(this);
        dc.or_dat_pos = new_or_pos;
        if (dos_files_[or_dat_dos_handle_]) {
            std::fseek(dos_files_[or_dat_dos_handle_], static_cast<long>(new_or_pos), SEEK_SET);
        }

        // Restore VGA Mode 12h screen via aligned memcpy (avoids unaligned UB on ARM32!) & present immediately
        {
            auto vga_snap = std::make_unique<VgaDevice::Snapshot>();
            std::memcpy(vga_snap.get(), raw.data() + vga_off, sizeof(VgaDevice::Snapshot));
            vga.import_snapshot(*vga_snap);
        }
        if (host.present_frame) {
            host.present_frame(vga, virtual_tick_count);
            vga.clear_dirty();
            vga.clear_dirty_rows();
        }

        // Restore active BGM track (clean 10ms anti-click fade-in)
        const int32_t trk = static_cast<int32_t>(bgm_track_u32);
        if (trk >= 2 && trk <= 99) {
            audio.play_cd_track(trk);
        } else {
            audio.stop_cd_track();
        }

        active_module_fingerprint_ = cur_fp;
        if (hdr.seq_id > snapshot_seq_) snapshot_seq_ = hdr.seq_id;
        set_next_module_id(static_cast<uint16_t>(hdr.module_id));
        resume_from_snapshot = true;
        last_autosave_us_ = host.now_us ? host.now_us() : 0;
        last_autosave_tick_ = virtual_tick_count;

        // Arm 3-second boot-loop guard (cleared after 180 stable ticks)
        write_resume_guard_seq(state_dir, hdr.seq_id);
        resume_guard_ticks_ = 180u;

        log_msg("Restored Instant Save State seq=" + std::to_string(hdr.seq_id) +
                " module=" + mod_it->second.name +
                " cs:ip=" + ([](uint16_t cs, uint16_t ip){ char b[16]; std::snprintf(b, sizeof(b), "%04X:%04X", cs, ip); return std::string(b); })(cpu.cs, cpu.ip));
        if (host.on_state_event) host.on_state_event("restored");
        return true;
    }

    // All candidates skipped/invalid -> clear stale guard and boot cleanly to Title
    remove_file_quiet(guard_path(state_dir));
    if (bad_seq != 0u && host.on_state_event) host.on_state_event("fallback_title");
    return false;
}

int Machine::run_single_module(int module_id) {
    auto it = modules_.find(module_id);
    if (it == modules_.end() || !it->second.entry) {
        log_msg("ERROR: module ID " + std::to_string(module_id) + " not registered");
        return -1;
    }
    const ModuleDescriptor& desc = it->second;
    active_module = &desc;
    cpu.halt_module = false;
    cpu.exit_code = 0;

    const bool is_resuming = resume_from_snapshot;
    if (!desc.is_clean_room && !is_resuming) {
        if (!load_mz_image(desc.dat_filename)) return -1;
    }
    // Reset VGA VBlank & pacing state machine on module entry
    reset_smooth_scroll_state();
    vb_in_retrace_ = false;
    vb_saw_active_ = false;
    pace_last_present_us_ = 0;
    pace_last_vga_seq_ = g_orfd_vga_write_seq;
    pace_last_io_seq_ = io_activity_seq_;
    pace_idle_yields_ = 0;
    pace_pending_present_ = false;
    pace_pending_since_us_ = 0;
    last_tick_us_ = 0;
    dir_cache(this).quit_snap_wait_ticks = 0;
    clear_input_queue();

    log_msg(std::string(is_resuming ? "Resuming module " : "Entering module ") + desc.name +
            (desc.is_clean_room ? " [CLEAN-ROOM]" : " [LIFTED]"));
    try {
        desc.entry(*this);
    } catch (const QuitModuleSignal&) {
        in_timer_cb_ = false;
        cpu.halt_module = true;
    } catch (const ReturnToTitleSignal&) {
        in_timer_cb_ = false;
        cpu.halt_module = true;
    }

    // Cleanup module-local timers & files (never close persistent OR.DAT handle 5)
    for (auto& t : timers_) t = TimerSlot{};
    close_module_files();
    active_module = nullptr;
    return cpu.exit_code;
}

int Machine::run_game_loop(int initial_module_id) {
    bool resumed = false;
    if (initial_module_id == 6 && instant_save_enabled && !state_dir.empty()) {
        if (try_restore_latest_instant_save()) {
            resumed = true;
        }
    }
    if (!resumed) {
        set_next_module_id(static_cast<uint16_t>(initial_module_id));
    }
    while (!quit_requested) {
        const uint16_t mod = next_module_id();
        if (mod == 7) break; // Normal exit
        if (mod == 5) { set_next_module_id(7); break; }
        if (mod > 9 || mod == 4) {
            log_msg("Unknown module transition id=" + std::to_string(mod) + "; exiting");
            break;
        }
        const int rc = run_single_module(mod);
        if (rc < 0) return rc;
        if (return_to_title_requested) {
            return_to_title_requested = false;
            clear_instant_save_states();
            audio.stop_cd_track();
            audio.stop_sfx();
            set_next_module_id(6);
            continue;
        }
        // Gameplay module returned naturally to Title (e.g. Game Over / Quit to Title) -> clear auto-resume
        if (!quit_requested && mod <= 3u && next_module_id() == 6u) {
            clear_instant_save_states();
        }
        // APPARE.EXE 0x5d9..0x5ef: OPENING (8) and ENDING (9) return to ORTITLE (6)
        if (mod == 8 || mod == 9) {
            set_next_module_id(6);
        }
        // Entering a gameplay module (e.g., Title->Field, Field<->Battle, Minigame) -> schedule instant autosave!
        if (!quit_requested && instant_save_enabled && next_module_id() <= 3u) {
            last_autosave_us_ = host.now_us ? host.now_us() : 0;
            last_autosave_tick_ = virtual_tick_count;
            request_instant_save(false);
        }
        if (deterministic_mode && max_virtual_ticks > 0 && virtual_tick_count >= max_virtual_ticks) {
            break;
        }
    }
    flush_pending_instant_save();
    audio.stop_cd_track();
    audio.stop_sfx();
    return 0;
}

// 0 = Normal DOS speed (hold L for 60Hz dash), 1 = Native 2x walk speed (20-30Hz), 2 = Always 60Hz turbo walk
int g_orfd_walk_speed_mode = 0;
// Optional QoL toggle (default OFF): suppresses random encounters ONLY while walking on ORFIELD Overworld (map_id == 0)
bool g_orfd_overworld_no_encounter = false;
// 60Hz Smooth-Scroll 3-layer sub-pixel camera interpolation (default ON)
bool g_orfd_smooth_scroll_enabled = true;

namespace {
bool g_orfd_dash_forced = false;
constexpr uint32_t kOrfieldDgroupLin = 0x2C060u; // ORFIELD fixed Borland DGROUP segment (0x2C06:0000)

// Isolate a single highest-priority key bit for RPG menus/dialogues (ORFIELD/ORBTL/ORTITLE),
// because several original DOS loops check exact equality (`key == 0x80` / `switch(key)`),
// which silently rejects overlapping direction+confirm thumb-rolls or L-dash+confirm!
uint16_t sanitize_rpg_key_mask(uint16_t raw) {
    if (raw == 0) return 0;
    // Priority: Confirm (Space/Enter/Z) > Cancel (X/Esc) > Directions (Up/Down/Left/Right)
    static constexpr uint16_t kOrder[] = {
        kKeySpace, kKeyEnter, kKeyZ, kKeyX, kKeyEsc,
        kKeyUp, kKeyDown, kKeyLeft, kKeyRight
    };
    for (uint16_t bit : kOrder) {
        if (raw & bit) return bit;
    }
    return raw;
}
} // namespace

void Machine::notify_input_edges(uint16_t edge_mask) {
    external_edges_ |= edge_mask;
}

void Machine::clear_input_queue() {
    tap_fifo_len_ = 0;
    external_edges_ = 0;
    clean_edge_latch_ = 0;
    last_03ee_delivered_ = 0;
    pending_03f6_tap_ = 0;
    pending_03f6_ttl_ = 0;
    w16(&ram[0x03EE], 0);
    w16(&ram[0x03F6], 0);
}

uint16_t Machine::consume_clean_edges() {
    const uint16_t e = clean_edge_latch_;
    clean_edge_latch_ = 0;
    return e;
}

void Machine::update_input_keys(uint16_t held_mask) {
    // Combine hardware ring-buffer rising edges (capturing sub-16ms quick taps between VSyncs!)
    // with level-transition edges for desktop/test callers.
    const uint16_t new_edges = static_cast<uint16_t>(external_edges_ | (held_mask & ~phys_held_keys_));
    external_edges_ = 0;
    phys_held_keys_ = held_mask;
    prev_held_keys_ = held_mask;
    clean_edge_latch_ |= new_edges;

    // Decay buffered tap TTLs (8 ticks = ~133ms max window: bridges 4-5 tick walk steps & menu redraws)
    int w = 0;
    for (int i = 0; i < tap_fifo_len_; ++i) {
        if (tap_fifo_[i].ttl > 1u) {
            tap_fifo_[w] = TapEvent{tap_fifo_[i].mask, static_cast<uint8_t>(tap_fifo_[i].ttl - 1u)};
            ++w;
        }
    }
    tap_fifo_len_ = w;
    if (pending_03f6_ttl_ > 1u) {
        --pending_03f6_ttl_;
    } else {
        pending_03f6_ttl_ = 0;
        pending_03f6_tap_ = 0;
    }

    // Enqueue newly pressed keys into the tap FIFO (action keys prioritized over simultaneous direction overlap)
    const uint16_t tap_bits = static_cast<uint16_t>(new_edges & ~kKeyLShift);
    if (tap_bits != 0) {
        static constexpr uint16_t kEnqueueOrder[] = {
            kKeySpace, kKeyEnter, kKeyZ, kKeyX, kKeyEsc,
            kKeyUp, kKeyDown, kKeyLeft, kKeyRight
        };
        for (uint16_t bit : kEnqueueOrder) {
            if (!(tap_bits & bit)) continue;
            if (tap_fifo_len_ >= kTapFifoCap) {
                for (int i = 1; i < kTapFifoCap; ++i) tap_fifo_[i - 1] = tap_fifo_[i];
                tap_fifo_len_ = kTapFifoCap - 1;
            }
            tap_fifo_[tap_fifo_len_++] = TapEvent{bit, 8u};
        }
        pending_03f6_tap_ |= tap_bits;
        pending_03f6_ttl_ = 8u;
    }

    // Keep conventional RAM mirror synced for any indirect/debug reads
    w16(&ram[0x03EE], held_mask);
    w16(&ram[0x03F6], held_mask);

    // Native ORFIELD fast-walk (ds:0x005c = 1 in fixed DGROUP 0x2C06) with clean release restore!
    if (active_module && active_module->module_id == 0) {
        const bool walking = ((held_mask | pending_03f6_tap_) & (kKeyUp | kKeyDown | kKeyLeft | kKeyRight)) != 0;
        const bool want_turbo = walking &&
            ((g_orfd_walk_speed_mode == 2) || (dash_assist_enabled && (held_mask & kKeyLShift)));
        if (want_turbo) {
            w16(&ram[kOrfieldDgroupLin + 0x005Cu], 1u);
            g_orfd_dash_forced = true;
        } else if (g_orfd_dash_forced) {
            w16(&ram[kOrfieldDgroupLin + 0x005Cu], 0u);
            g_orfd_dash_forced = false;
        }
    } else {
        g_orfd_dash_forced = false;
    }
}

uint16_t Machine::read_input_03ee() {
    if (active_module && active_module->is_clean_room) {
        return phys_held_keys_;
    }
    const int mod_id = active_module ? active_module->module_id : -1;
    const bool is_rpg = (mod_id == 0 || mod_id == 1 || mod_id == 6);
    uint16_t clean_phys = is_rpg ? sanitize_rpg_key_mask(phys_held_keys_) : phys_held_keys_;

    // ORFIELD status sub-screen (2196:0f9c) originally checks ONLY `di == 0x40` (Esc).
    // Translate Circle (kKeyX = 0x20) -> kKeyEsc (0x40) on that exact screen so ○ cancels everywhere!
    auto map_status_cancel = [&](uint16_t v) -> uint16_t {
        if (mod_id == 0 && cpu.cs == 0x1000u && (v & kKeyX) != 0) {
            const uint16_t ret_ip = mem_r16(cpu.ss, cpu.sp());
            const uint16_t ret_cs = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 2u));
            if (ret_cs == 0x2196u && ret_ip == 0x0f9cu) {
                return static_cast<uint16_t>((v & ~kKeyX) | kKeyEsc);
            }
        }
        return v;
    };

    // State 1: Previous read delivered a key -> caller is typically in `while (read_03EE() != 0)`!
    if (last_03ee_delivered_ != 0) {
        // Still physically holding the exact same key with no newer tap queued -> hold steady (no auto-repeat)
        if ((clean_phys & last_03ee_delivered_) != 0 && tap_fifo_len_ == 0) {
            return map_status_cancel(clean_phys);
        }
        // Key was released OR a fresh quick-tap is queued -> deliver 0 ONCE so wait-release exits immediately!
        last_03ee_delivered_ = 0;
        return 0;
    }

    // State 2: Ready to accept a new press -> deliver buffered quick-tap FIFO first!
    if (tap_fifo_len_ > 0) {
        const uint16_t k = tap_fifo_[0].mask;
        for (int i = 1; i < tap_fifo_len_; ++i) tap_fifo_[i - 1] = tap_fifo_[i];
        --tap_fifo_len_;
        pending_03f6_tap_ = static_cast<uint16_t>(pending_03f6_tap_ & ~k);
        if (pending_03f6_tap_ == 0) pending_03f6_ttl_ = 0;
        last_03ee_delivered_ = k;
        return map_status_cancel(k);
    }

    // Fallback: currently held key
    if (clean_phys != 0) {
        last_03ee_delivered_ = clean_phys;
        return map_status_cancel(clean_phys);
    }
    return 0;
}

uint16_t Machine::read_input_03f6() {
    if (active_module && active_module->is_clean_room) {
        return phys_held_keys_;
    }
    const uint16_t ret = static_cast<uint16_t>(phys_held_keys_ | pending_03f6_tap_);
    if (pending_03f6_tap_ != 0) {
        const uint16_t consumed = pending_03f6_tap_;
        pending_03f6_tap_ = 0;
        pending_03f6_ttl_ = 0;
        // Purge bits consumed by freewalk (e.g., △ opening Camp Menu) from tap_fifo_ so
        // the newly opened menu doesn't immediately consume the same △ and close itself!
        int w = 0;
        for (int i = 0; i < tap_fifo_len_; ++i) {
            if ((tap_fifo_[i].mask & consumed) == 0) {
                tap_fifo_[w++] = tap_fifo_[i];
            }
        }
        tap_fifo_len_ = w;
        if (consumed & kKeyEsc) {
            last_03ee_delivered_ = kKeyEsc;
        }
    }
    return ret;
}

void Machine::reset_pacing_clock() {
    last_tick_us_ = 0;
    pace_last_present_us_ = 0;
    pace_pending_present_ = false;
    pace_idle_yields_ = 0;
    pace_last_reg_sig_ = 0;
    smooth_step_.active = false;
}

void Machine::reset_smooth_scroll_state() {
    vga.end_write_mask();
    vga.clear_pending_scroll();
    page_layers_[0].valid = false;
    page_layers_[0].has_fg = false;
    page_layers_[1].valid = false;
    page_layers_[1].has_fg = false;
    smooth_step_ = OrfieldSmoothStep{};
    smooth_last_flip_seq_ = vga.flip_count();
    smooth_prev_cam_valid_ = false;
    smooth_prev_cam_map_ = 0xFFFFu;
    smooth_prev_hero_svalid_ = false;
    smooth_prev_pal_valid_ = false;
    ow_scroll_dx_ = 0;
    ow_scroll_dy_ = 0;
    ow_scroll_flips_left_ = 0;
    sprite_cap_in_hero_ = false;
    sprite_cap_in_fg_ = false;
}

void Machine::orfield_arm_overworld_scroll(int16_t dx, int16_t dy) {
    if (!g_orfd_smooth_scroll_enabled) return;
    ow_scroll_dx_ = dx;
    ow_scroll_dy_ = dy;
    ow_scroll_flips_left_ = 2u; // Overworld walks in 2 alternating 8px half-steps
}

void Machine::orfield_on_sprites_begin() {
    if (!g_orfd_smooth_scroll_enabled) return;
    vga.end_write_mask();
    sprite_cap_in_hero_ = false;
    sprite_cap_in_fg_ = false;
    const uint16_t vseg = r16(&ram_ptr_[kOrfieldDgroupLin + 0x0022u]);
    sprite_cap_page_ = (vseg == 0xA800u) ? 0x8000u : 0x0000u;
}

void Machine::orfield_on_sprite_draw_enter() {
    if (!g_orfd_smooth_scroll_enabled) return;
    // Stack at fn_115_1299_0b92 entry (before push bp): [sp+0]=ret_ip, [sp+2]=ret_cs, [sp+4]=sprite_idx
    const uint16_t sprite_idx = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 4u));
    const uint16_t hero_idx = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9E96u]);
    if (sprite_idx != hero_idx) return;

    const uint16_t vseg = r16(&ram_ptr_[kOrfieldDgroupLin + 0x0022u]);
    sprite_cap_page_ = (vseg == 0xA800u) ? 0x8000u : 0x0000u;

    if (hero_write_mask_.size() != 32000u) {
        hero_write_mask_.assign(32000u, 0u);
        fg_write_mask_.assign(32000u, 0u);
        for (int p = 0; p < 4; ++p) hero_before_planes_[p].resize(32000u);
    } else if (hero_mask_dirty_min_ <= hero_mask_dirty_max_ && hero_mask_dirty_max_ < 32000u) {
        std::memset(hero_write_mask_.data() + hero_mask_dirty_min_, 0,
                    static_cast<size_t>(hero_mask_dirty_max_ - hero_mask_dirty_min_) + 1u);
    }
    hero_mask_dirty_min_ = 0xFFFFu;
    hero_mask_dirty_max_ = 0u;

    // Save pure 4-plane background (+ behind-hero NPCs) on this draw page before hero overwrites it
    for (int p = 0; p < 4; ++p) {
        std::memcpy(hero_before_planes_[p].data(), vga.plane(p).data() + sprite_cap_page_, 32000u);
    }
    sprite_cap_in_hero_ = true;
    vga.begin_write_mask(hero_write_mask_.data(), sprite_cap_page_);
}

void Machine::orfield_on_sprite_draw_exit() {
    if (!sprite_cap_in_hero_) return;
    sprite_cap_in_hero_ = false;
    uint16_t min_off = 0xFFFFu, max_off = 0u;
    vga.end_write_mask(&min_off, &max_off);
    hero_mask_dirty_min_ = min_off;
    hero_mask_dirty_max_ = max_off;

    auto& layer = page_layers_[(sprite_cap_page_ >> 15) & 1u];
    layer.valid = false;
    layer.has_fg = false;
    layer.page_base = sprite_cap_page_;

    if (min_off > max_off || max_off >= 32000u) return;

    int y0 = 400, y1 = -1, bx0 = 80, bx1 = -1;
    const int row_a = static_cast<int>(min_off / 80u);
    const int row_b = std::min(399, static_cast<int>(max_off / 80u));
    for (int y = row_a; y <= row_b; ++y) {
        const uint8_t* mrow = hero_write_mask_.data() + y * 80;
        for (int bx = 0; bx < 80; ++bx) {
            if (mrow[bx] != 0u) {
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
                if (bx < bx0) bx0 = bx;
                if (bx > bx1) bx1 = bx;
            }
        }
    }
    if (y1 < y0 || bx1 < bx0) return;

    const int hw = (bx1 - bx0 + 1) * 8;
    const int hh = (y1 - y0 + 1);
    if (hw <= 0 || hh <= 0 || hw > 128 || hh > 128) return;

    layer.hx0 = static_cast<int16_t>(bx0 * 8);
    layer.hy0 = static_cast<int16_t>(y0);
    layer.hw = static_cast<int16_t>(hw);
    layer.hh = static_cast<int16_t>(hh);
    const size_t npix = static_cast<size_t>(hw) * static_cast<size_t>(hh);
    layer.hero_idx.resize(npix);
    layer.hero_mask.resize(npix);
    layer.under_hero_idx.resize(npix);

    const uint8_t* vp0 = vga.plane(0).data() + sprite_cap_page_;
    const uint8_t* vp1 = vga.plane(1).data() + sprite_cap_page_;
    const uint8_t* vp2 = vga.plane(2).data() + sprite_cap_page_;
    const uint8_t* vp3 = vga.plane(3).data() + sprite_cap_page_;
    const uint8_t* bp0 = hero_before_planes_[0].data();
    const uint8_t* bp1 = hero_before_planes_[1].data();
    const uint8_t* bp2 = hero_before_planes_[2].data();
    const uint8_t* bp3 = hero_before_planes_[3].data();

    for (int ly = 0; ly < hh; ++ly) {
        const int y = y0 + ly;
        uint8_t* h_idx = layer.hero_idx.data() + static_cast<size_t>(ly) * hw;
        uint8_t* h_msk = layer.hero_mask.data() + static_cast<size_t>(ly) * hw;
        uint8_t* u_idx = layer.under_hero_idx.data() + static_cast<size_t>(ly) * hw;
        for (int lbx = 0; lbx <= (bx1 - bx0); ++lbx) {
            const int rel = y * 80 + (bx0 + lbx);
            const uint8_t m = hero_write_mask_[rel];
            const uint8_t a0 = vp0[rel], a1 = vp1[rel], a2 = vp2[rel], a3 = vp3[rel];
            const uint8_t c0 = bp0[rel], c1 = bp1[rel], c2 = bp2[rel], c3 = bp3[rel];
            for (int bit = 0; bit < 8; ++bit) {
                const int sh = 7 - bit;
                const int lx = lbx * 8 + bit;
                h_msk[lx] = static_cast<uint8_t>((m >> sh) & 1u);
                h_idx[lx] = static_cast<uint8_t>(
                    ((a0 >> sh) & 1u) | (((a1 >> sh) & 1u) << 1) |
                    (((a2 >> sh) & 1u) << 2) | (((a3 >> sh) & 1u) << 3));
                u_idx[lx] = static_cast<uint8_t>(
                    ((c0 >> sh) & 1u) | (((c1 >> sh) & 1u) << 1) |
                    (((c2 >> sh) & 1u) << 2) | (((c3 >> sh) & 1u) << 3));
            }
        }
    }
    layer.valid = true;
    layer.capture_seq = ++sprite_capture_seq_;

    // Track any subsequent draws (in-front NPCs, roofs 135b:0071, town overlays 15b5:1c3d)
    if (fg_mask_dirty_min_ <= fg_mask_dirty_max_ && fg_mask_dirty_max_ < 32000u) {
        std::memset(fg_write_mask_.data() + fg_mask_dirty_min_, 0,
                    static_cast<size_t>(fg_mask_dirty_max_ - fg_mask_dirty_min_) + 1u);
    }
    fg_mask_dirty_min_ = 0xFFFFu;
    fg_mask_dirty_max_ = 0u;
    sprite_cap_in_fg_ = true;
    vga.begin_write_mask(fg_write_mask_.data(), sprite_cap_page_);
}

void Machine::orfield_on_fg_npcs_end() {
    if (!sprite_cap_in_fg_) return;
    // Stop VGA write-mask right before fn_117_135b_0071 / fn_166_15b5_1c3d so fn_42_1000_15fd's
    // software RMW never pollutes fg_write_mask_ with transparent hero pixels!
    // Exact 0x0400 occluder tile masks across the full +-24px stride box are OR'd in orfield_on_sprites_end().
    uint16_t min_off = 0xFFFFu, max_off = 0u;
    vga.end_write_mask(&min_off, &max_off);
    fg_mask_dirty_min_ = min_off;
    fg_mask_dirty_max_ = max_off;
}

void Machine::orfield_on_sprites_end() {
    if (!sprite_cap_in_fg_) return;
    sprite_cap_in_fg_ = false;
    vga.end_write_mask();

    auto& layer = page_layers_[(sprite_cap_page_ >> 15) & 1u];
    layer.has_fg = false;
    if (!layer.valid) return;

    // Extract foreground overlay pixels (in-front NPCs + ALL 0x0400 map occluders with exact 1-bit masks)
    // across a +/-24px padded box around hero so both entering & leaving roofs/walls/fences/trees
    // stay 100% in front of the hero during Camera-Pan AND Edge/Indoor Hero-Glide!
    const int pad_bx = (layer.hw <= 104) ? 3 : 2;
    const int pad_y  = (layer.hh <= 104) ? 24 : 16;
    const int fbx0 = std::max(0, static_cast<int>(layer.hx0 / 8) - pad_bx);
    const int fbx1 = std::min(79, static_cast<int>((layer.hx0 + layer.hw) / 8) + pad_bx - 1);
    const int fy0 = std::max(0, static_cast<int>(layer.hy0) - pad_y);
    const int fy1 = std::min(399, static_cast<int>(layer.hy0 + layer.hh) + pad_y - 1);

    // Town / Dungeon / Indoor maps (map_id != 0, matching fn_111_1299_07c4 @ 0x08bb):
    // OR exact 1-bit opaque masks (ds:0x0042) for EVERY 0x0400 map occluder tile inside the padded box
    // (fixes both missed adjacent non-dirty occluders AND transparent-pixel hero-ghost pollution!)
    if (r16(shared_state() + 0x0BB0u) != 0u) {
        const uint16_t map_seg  = r16(&ram_ptr_[kOrfieldDgroupLin + 0x003Eu]);
        const uint16_t mask_seg = r16(&ram_ptr_[kOrfieldDgroupLin + 0x0042u]);
        const uint16_t anim_off = r16(&ram_ptr_[kOrfieldDgroupLin + 0x0056u]);
        const uint16_t hero_tx  = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F18u]);
        const uint16_t hero_ty  = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F16u]);
        const uint16_t map_w    = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F1Cu]);
        const uint16_t map_h    = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F1Au]);
        if (map_seg != 0u && mask_seg != 0u && map_w > 0u && map_h > 0u) {
            int cam_x = 0;
            if (hero_tx <= 0x13u || map_w <= 0x28u) {
                cam_x = 0;
            } else if (hero_tx > static_cast<uint16_t>(map_w - 0x15u)) {
                cam_x = static_cast<int>(map_w - 0x28u);
            } else {
                cam_x = static_cast<int>(hero_tx) - 0x13;
            }
            int cam_y = 0;
            if (hero_ty <= 0x0Du || map_h <= 0x19u) {
                cam_y = 0;
            } else if (hero_ty > static_cast<uint16_t>(map_h - 0x0Cu)) {
                cam_y = static_cast<int>(map_h - 0x19u);
            } else {
                cam_y = static_cast<int>(hero_ty) - 0x0D;
            }
            if (cam_y < 0) cam_y = 0;

            const int tx0 = fbx0 >> 1;
            const int tx1 = std::min(39, fbx1 >> 1);
            const int ty0 = fy0 >> 4;
            const int ty1 = std::min(24, fy1 >> 4);
            for (int ty = ty0; ty <= ty1; ++ty) {
                const int my = cam_y + ty;
                if (my < 0 || my >= static_cast<int>(map_h)) continue;
                for (int tx = tx0; tx <= tx1; ++tx) {
                    const int mx = cam_x + tx;
                    if (mx < 0 || mx >= static_cast<int>(map_w)) continue;
                    const uint32_t map_off = static_cast<uint32_t>(my * static_cast<int>(map_w) + mx) * 2u;
                    if (map_off + 2u > 0x10000u) continue;
                    const uint16_t tw = mem_r16(map_seg, static_cast<uint16_t>(map_off));
                    if ((tw & 0x0400u) == 0u) continue;

                    const uint16_t tile_idx = static_cast<uint16_t>((tw & 0x03FFu) + ((tw & 0x2000u) ? anim_off : 0u));
                    const uint16_t mask_off = static_cast<uint16_t>(tile_idx << 5);
                    for (int r = 0; r < 16; ++r) {
                        const int y = (ty << 4) + r;
                        if (y < fy0 || y > fy1) continue;
                        // ds:0x0042 bit == 1 is transparent, bit == 0 is opaque foreground occluder!
                        const uint8_t opq0 = static_cast<uint8_t>(~mem_r8(mask_seg, static_cast<uint16_t>(mask_off + r * 2)));
                        const uint8_t opq1 = static_cast<uint8_t>(~mem_r8(mask_seg, static_cast<uint16_t>(mask_off + r * 2 + 1)));
                        if (opq0 != 0u) {
                            const uint16_t rel = static_cast<uint16_t>(y * 80 + tx * 2);
                            fg_write_mask_[rel] |= opq0;
                            if (rel < fg_mask_dirty_min_) fg_mask_dirty_min_ = rel;
                            if (rel > fg_mask_dirty_max_) fg_mask_dirty_max_ = rel;
                        }
                        if (opq1 != 0u) {
                            const uint16_t rel = static_cast<uint16_t>(y * 80 + tx * 2 + 1);
                            fg_write_mask_[rel] |= opq1;
                            if (rel < fg_mask_dirty_min_) fg_mask_dirty_min_ = rel;
                            if (rel > fg_mask_dirty_max_) fg_mask_dirty_max_ = rel;
                        }
                    }
                }
            }
        }
    }

    if (fg_mask_dirty_min_ > fg_mask_dirty_max_ || fg_mask_dirty_max_ >= 32000u) return;

    bool any_fg = false;
    for (int y = fy0; y <= fy1 && !any_fg; ++y) {
        const uint8_t* mrow = fg_write_mask_.data() + y * 80;
        for (int bx = fbx0; bx <= fbx1; ++bx) {
            if (mrow[bx] != 0u) { any_fg = true; break; }
        }
    }
    if (!any_fg) return;

    const int fw = (fbx1 - fbx0 + 1) * 8;
    const int fh = (fy1 - fy0 + 1);
    if (fw <= 0 || fh <= 0 || fw > 158 || fh > 158) return;

    layer.fx0 = static_cast<int16_t>(fbx0 * 8);
    layer.fy0 = static_cast<int16_t>(fy0);
    layer.fw = static_cast<int16_t>(fw);
    layer.fh = static_cast<int16_t>(fh);
    const size_t npix = static_cast<size_t>(fw) * static_cast<size_t>(fh);
    layer.fg_idx.resize(npix);
    layer.fg_mask.resize(npix);

    const uint8_t* vp0 = vga.plane(0).data() + sprite_cap_page_;
    const uint8_t* vp1 = vga.plane(1).data() + sprite_cap_page_;
    const uint8_t* vp2 = vga.plane(2).data() + sprite_cap_page_;
    const uint8_t* vp3 = vga.plane(3).data() + sprite_cap_page_;
    for (int ly = 0; ly < fh; ++ly) {
        const int y = fy0 + ly;
        uint8_t* f_idx = layer.fg_idx.data() + static_cast<size_t>(ly) * fw;
        uint8_t* f_msk = layer.fg_mask.data() + static_cast<size_t>(ly) * fw;
        for (int lbx = 0; lbx <= (fbx1 - fbx0); ++lbx) {
            const int rel = y * 80 + (fbx0 + lbx);
            const uint8_t m = fg_write_mask_[rel];
            const uint8_t a0 = vp0[rel], a1 = vp1[rel], a2 = vp2[rel], a3 = vp3[rel];
            for (int bit = 0; bit < 8; ++bit) {
                const int sh = 7 - bit;
                const int lx = lbx * 8 + bit;
                f_msk[lx] = static_cast<uint8_t>((m >> sh) & 1u);
                f_idx[lx] = static_cast<uint8_t>(
                    ((a0 >> sh) & 1u) | (((a1 >> sh) & 1u) << 1) |
                    (((a2 >> sh) & 1u) << 2) | (((a3 >> sh) & 1u) << 3));
            }
        }
    }
    layer.has_fg = true;
}

void Machine::play_wav_index(uint16_t index) {
    if (index >= 99u) return;
    const uint32_t tbl_base = static_cast<uint32_t>(kWavTableSeg) << 4;
    const uint32_t start = r32(&ram[tbl_base + static_cast<uint32_t>(index) * 4u]);
    const uint32_t end   = r32(&ram[tbl_base + static_cast<uint32_t>(index + 1u) * 4u]);
    if (end > start + 0x2Cu) {
        audio.play_sfx_slice(start + 0x2Cu, end - (start + 0x2Cu), 11111u);
    }
}

void Machine::poll_yield_slow(bool force_tick) {
    if (return_to_title_requested && !in_timer_cb_) {
        cpu.halt_module = true;
        if (active_module != nullptr) throw ReturnToTitleSignal{};
        return;
    }
    if (quit_requested && !in_timer_cb_) {
        cpu.halt_module = true;
        if (active_module != nullptr) throw QuitModuleSignal{};
        return;
    }
    if (in_timer_cb_ || cpu.halt_module) {
        if (!force_tick) yield_budget = 0;
        return;
    }
    if (!force_tick) {
        yield_budget = 0;
    }

    if (deterministic_mode) {
        fire_60hz_tick(false);
        if (max_virtual_ticks > 0 && virtual_tick_count >= max_virtual_ticks) {
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) throw QuitModuleSignal{};
        }
        return;
    }

    const uint64_t now = host.now_us ? host.now_us() : 0;
    constexpr uint64_t kFrameUs = 16667; // 60 Hz
    if (last_tick_us_ == 0) {
        fire_60hz_tick(false);
        return;
    }

    if (force_tick) {
        if (pace_pending_present_) {
            flush_present();
            return;
        }
        if (host.sleep_us && now < last_tick_us_ + kFrameUs) {
            const uint64_t rem = (last_tick_us_ + kFrameUs) - now;
            if (rem > 500 && rem <= kFrameUs) {
                host.sleep_us(static_cast<uint32_t>(rem));
            }
        }
        fire_60hz_tick(false);
        return;
    }

    // Cooperative background yield (fallback when caller did not provide clean cs:ip)
    const uint32_t cur_vga_seq = g_orfd_vga_write_seq;
    const uint32_t cur_io_seq = io_activity_seq_;
    const bool vga_active = (cur_vga_seq != pace_last_vga_seq_);
    const bool io_active = (cur_io_seq != pace_last_io_seq_);
    pace_last_vga_seq_ = cur_vga_seq;
    pace_last_io_seq_ = cur_io_seq;

    const uint64_t reg_sig =
        (static_cast<uint64_t>(cpu.cs) << 48) ^
        (static_cast<uint64_t>(cpu.sp()) << 32) ^
        (static_cast<uint64_t>(cpu.si()) << 16) ^
        static_cast<uint64_t>(cpu.di()) ^
        (static_cast<uint64_t>(cpu.ax()) << 24) ^
        (static_cast<uint64_t>(cpu.bx()) << 8) ^
        static_cast<uint64_t>(cpu.cx() ^ cpu.dx());
    const bool same_regs = (reg_sig == pace_last_reg_sig_);
    pace_last_reg_sig_ = reg_sig;

    if (vga_active || io_active) pace_idle_yields_ = 0;
    else ++pace_idle_yields_;

    if (pace_pending_present_) {
        if ((!vga_active && !io_active && pace_idle_yields_ >= 2u) ||
            now >= pace_pending_since_us_ + 12000u) {
            flush_present();
        }
        return;
    }

    if (host.sleep_us == nullptr) {
        const uint64_t idle_threshold = same_regs ? 1000u : 10000u;
        if (!vga_active && !io_active && pace_idle_yields_ >= 2u &&
            now >= pace_last_present_us_ + idle_threshold) {
            run_60hz_timer_and_input(false);
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
            return;
        }
        const uint64_t active_cap = vga_active ? 20000u : 16667u;
        if (now >= pace_last_present_us_ + active_cap) {
            fire_60hz_tick(false);
        }
    } else {
        if (now >= pace_last_present_us_ + kFrameUs) {
            if (vga_active && now < pace_last_present_us_ + 28000u) return;
            run_60hz_timer_and_input(false);
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
        }
    }
}

void Machine::poll_yield_slow_at(uint16_t cs, uint16_t ip, bool force_tick) {
    if (return_to_title_requested && !in_timer_cb_) {
        cpu.halt_module = true;
        if (active_module != nullptr) throw ReturnToTitleSignal{};
        return;
    }
    if (quit_requested && !in_timer_cb_) {
        cpu.halt_module = true;
        if (active_module != nullptr) throw QuitModuleSignal{};
        return;
    }
    if (in_timer_cb_ || cpu.halt_module) {
        if (!force_tick) yield_budget = 0;
        return;
    }

    auto maybe_take_snapshot = [&]() {
        if (!snapshot_pending_) return;
        if (can_capture_instant_save_now()) {
            const bool do_sync = snapshot_sync_ || quit_after_snapshot_;
            snapshot_pending_ = false;
            snapshot_sync_ = false;
            (void)capture_and_dispatch_snapshot(cs, ip, do_sync);
            if (quit_after_snapshot_) {
                quit_after_snapshot_ = false;
                dir_cache(this).quit_snap_wait_ticks = 0;
                quit_requested = true;
                cpu.halt_module = true;
                if (active_module != nullptr) throw QuitModuleSignal{};
            }
        } else if (quit_after_snapshot_) {
            // Do not stall quit if a dynamic DOS file handle cannot close
            quit_after_snapshot_ = false;
            dir_cache(this).quit_snap_wait_ticks = 0;
            snapshot_pending_ = false;
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) throw QuitModuleSignal{};
        }
    };

    // 1. Honor any already-pending snapshot immediately at this exact instruction boundary (cs:ip)
    maybe_take_snapshot();

    if (!force_tick) {
        yield_budget = 0;
    }

    if (deterministic_mode) {
        fire_60hz_tick(true);
        maybe_take_snapshot();
        if (max_virtual_ticks > 0 && virtual_tick_count >= max_virtual_ticks) {
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) throw QuitModuleSignal{};
        }
        return;
    }

    const uint64_t now = host.now_us ? host.now_us() : 0;
    constexpr uint64_t kFrameUs = 16667; // 60 Hz
    if (last_tick_us_ == 0) {
        fire_60hz_tick(true);
        maybe_take_snapshot();
        return;
    }

    if (force_tick) {
        if (pace_pending_present_) {
            flush_present();
            return;
        }
        if (host.sleep_us && now < last_tick_us_ + kFrameUs) {
            const uint64_t rem = (last_tick_us_ + kFrameUs) - now;
            if (rem > 500 && rem <= kFrameUs) {
                host.sleep_us(static_cast<uint32_t>(rem));
            }
        }
        fire_60hz_tick(true);
        maybe_take_snapshot();
        return;
    }

    // Cooperative background yield (timer-wait loops like while (ds:0x0028 < N), idle loops, loading)
    const uint32_t cur_vga_seq = g_orfd_vga_write_seq;
    const uint32_t cur_io_seq = io_activity_seq_;
    const bool vga_active = (cur_vga_seq != pace_last_vga_seq_);
    const bool io_active = (cur_io_seq != pace_last_io_seq_);
    pace_last_vga_seq_ = cur_vga_seq;
    pace_last_io_seq_ = cur_io_seq;

    const uint64_t reg_sig =
        (static_cast<uint64_t>(cs) << 48) ^
        (static_cast<uint64_t>(cpu.sp()) << 32) ^
        (static_cast<uint64_t>(cpu.si()) << 16) ^
        static_cast<uint64_t>(cpu.di()) ^
        (static_cast<uint64_t>(cpu.ax()) << 24) ^
        (static_cast<uint64_t>(cpu.bx()) << 8) ^
        static_cast<uint64_t>(cpu.cx() ^ cpu.dx());
    const bool same_regs = (reg_sig == pace_last_reg_sig_);
    pace_last_reg_sig_ = reg_sig;

    if (vga_active || io_active) {
        pace_idle_yields_ = 0;
    } else {
        ++pace_idle_yields_;
    }

    if (pace_pending_present_) {
        if ((!vga_active && !io_active && pace_idle_yields_ >= 2u) ||
            now >= pace_pending_since_us_ + 12000u) {
            flush_present();
        }
        return;
    }

    if (host.sleep_us == nullptr) {
        const uint64_t idle_threshold = same_regs ? 1000u : 10000u;
        if (!vga_active && !io_active && pace_idle_yields_ >= 2u &&
            now >= pace_last_present_us_ + idle_threshold) {
            run_60hz_timer_and_input(true);
            maybe_take_snapshot();
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
            return;
        }
        const uint64_t active_cap = vga_active ? 20000u : 16667u;
        if (now >= pace_last_present_us_ + active_cap) {
            fire_60hz_tick(true);
            maybe_take_snapshot();
        }
    } else {
        if (now >= pace_last_present_us_ + kFrameUs) {
            if (vga_active && now < pace_last_present_us_ + 28000u) return;
            run_60hz_timer_and_input(true);
            maybe_take_snapshot();
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
        }
    }
}

void Machine::run_60hz_timer_and_input(bool at_clean_boundary) {
    ++virtual_tick_count;

    // Certify boot-loop guard healthy after 3 seconds (180 frames) of stable post-resume execution
    if (resume_guard_ticks_ > 0u) {
        if (--resume_guard_ticks_ == 0u && !state_dir.empty()) {
            remove_file_quiet(guard_path(state_dir));
            log_msg("Boot-loop guard cleared after 3s stable execution");
        }
    }

    // Bounded safety timeout if quit_after_snapshot_ ever lingers without hitting a poll_yield_at boundary
    if (quit_after_snapshot_) {
        auto& qwait = dir_cache(this).quit_snap_wait_ticks;
        if (++qwait >= 30u) {
            quit_after_snapshot_ = false;
            snapshot_pending_ = false;
            qwait = 0;
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) throw QuitModuleSignal{};
            return;
        }
    }

    if (host.poll_input) {
        uint16_t held = 0;
        bool quit = false;
        host.poll_input(held, quit);
        update_input_keys(held);
        if (return_to_title_requested) {
            cpu.halt_module = true;
            if (active_module != nullptr) throw ReturnToTitleSignal{};
            return;
        }
        if (quit) {
            if (instant_save_enabled && can_capture_instant_save_now() && !quit_after_snapshot_) {
                // Capture final synchronous snapshot at clean (cs:ip) boundary right before unwinding!
                quit_after_snapshot_ = true;
                dir_cache(this).quit_snap_wait_ticks = 0;
                snapshot_pending_ = true;
                snapshot_sync_ = true;
                yield_budget = yield_interval;
                return;
            }
            quit_after_snapshot_ = false;
            dir_cache(this).quit_snap_wait_ticks = 0;
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) {
                throw QuitModuleSignal{};
            }
            return;
        }
    }

    // Periodic power-loss protection autosave (every auto_save_interval_us_, default 30s)
    if (instant_save_enabled && auto_save_interval_us_ > 0u && !snapshot_pending_ &&
        can_capture_instant_save_now() && !deterministic_mode) {
        const uint64_t now = host.now_us ? host.now_us() : 0;
        if (last_autosave_us_ == 0u) {
            last_autosave_us_ = now;
            last_autosave_tick_ = virtual_tick_count;
        } else if (now >= last_autosave_us_ + auto_save_interval_us_ &&
                   virtual_tick_count >= last_autosave_tick_ + 60u) {
            snapshot_pending_ = true;
            snapshot_sync_ = false;
            yield_budget = yield_interval;
        }
    }
    if (snapshot_pending_ && !at_clean_boundary) {
        yield_budget = yield_interval;
    }

    // Invoke registered INT F1h 60Hz callbacks cleanly (matching APPARE.EXE 0x12a5..0x12ff)
    if (active_module && active_module->dispatch) {
        in_timer_cb_ = true;
        for (auto& slot : timers_) {
            if (!slot.active) continue;
            slot.accum += slot.freq_hz;
            if (slot.accum >= 60) {
                slot.accum -= 60;
                // Save full CPU register context like APPARE's IRQ0 handler
                CpuState saved = cpu;
                cpu.df = false;
                cpu.dispatch_redirect = false;
                // Push sentinel return address 0x0000:0x0000 so RETF returns to us cleanly
                push16(0x0000);
                push16(0x0000);
                const uint16_t expected_sp = static_cast<uint16_t>(cpu.sp() + 4);
                active_module->dispatch(*this, slot.cs, slot.ip);
                // Restore caller registers (keep stack balanced)
                const bool halted = cpu.halt_module;
                const uint16_t ec = cpu.exit_code;
                cpu = saved;
                cpu.set_sp(expected_sp);
                cpu.halt_module = halted;
                cpu.exit_code = ec;
            }
        }
        in_timer_cb_ = false;
    }

    // Native 2x walk speed mode (zero jitter, zero rebound): advances ORFIELD walk timer ds:0x0028
    // by +1 extra tick strictly while a direction key is held (Town 5->3 frames 20Hz, Overworld 4->2 frames 30Hz).
    if (g_orfd_walk_speed_mode == 1 && active_module && active_module->module_id == 0 &&
        (prev_held_keys_ & (kKeyUp | kKeyDown | kKeyLeft | kKeyRight))) {
        const uint16_t cnt = r16(&ram[kOrfieldDgroupLin + 0x0028u]);
        if (cnt > 0u && cnt < 5u) {
            w16(&ram[kOrfieldDgroupLin + 0x0028u], static_cast<uint16_t>(cnt + 1u));
        }
    }
}

void Machine::flush_present() {
    if (g_orfd_smooth_scroll_enabled && active_module && active_module->module_id == 0) {
        const uint64_t fseq = vga.flip_count();
        const uint16_t map_id = r16(shared_state() + 0x0BB0u);
        const uint16_t hero_tx = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F18u]);
        const uint16_t hero_ty = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F16u]);
        const uint16_t map_w   = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F1Cu]);
        const uint16_t map_h   = r16(&ram_ptr_[kOrfieldDgroupLin + 0x9F1Au]);

        // Exact ORFIELD clamped camera origin (1:1 with fn_116_135b_0007 & fn_303_1f05_0006):
        // Returns constant cam_x/cam_y whenever hero is in a non-panning map edge zone or small indoor map!
        int cam_x_i = 0;
        if (hero_tx <= 0x13u || map_w <= 0x28u) {
            cam_x_i = 0;
        } else if (hero_tx > static_cast<uint16_t>(map_w - 0x15u)) {
            cam_x_i = static_cast<int>(map_w - 0x28u);
        } else {
            cam_x_i = static_cast<int>(hero_tx) - 0x13;
        }
        int cam_y_i = 0;
        if (hero_ty <= 0x0Du || map_h <= 0x19u) {
            cam_y_i = 0;
        } else if (hero_ty > static_cast<uint16_t>(map_h - 0x0Cu)) {
            cam_y_i = static_cast<int>(map_h - 0x19u);
        } else {
            cam_y_i = static_cast<int>(hero_ty) - 0x0D;
        }
        if (cam_y_i < 0) cam_y_i = 0;
        const int16_t cam_x = static_cast<int16_t>(cam_x_i);
        const int16_t cam_y = static_cast<int16_t>(cam_y_i);

        // Distinguish real full-screen palette fades/switches (>=4 entries changed)
        // from 1-3 entry animated water/torch palette cycling in Town!
        bool pal_transition = false;
        if (vga.palette_dirty() || !smooth_prev_pal_valid_) {
            int changed = 0;
            for (int i = 0; i < 16; ++i) {
                const uint8_t r = vga.dac_r(static_cast<uint8_t>(i));
                const uint8_t g = vga.dac_g(static_cast<uint8_t>(i));
                const uint8_t b = vga.dac_b(static_cast<uint8_t>(i));
                if (smooth_prev_pal_valid_ &&
                    (r != smooth_prev_pal_[i][0] || g != smooth_prev_pal_[i][1] || b != smooth_prev_pal_[i][2])) {
                    ++changed;
                }
                smooth_prev_pal_[i][0] = r;
                smooth_prev_pal_[i][1] = g;
                smooth_prev_pal_[i][2] = b;
            }
            if (smooth_prev_pal_valid_ && changed >= 4) {
                pal_transition = true;
            }
            smooth_prev_pal_valid_ = true;
        }

        if (pal_transition || (smooth_step_.active && smooth_step_.map_id != map_id)) {
            smooth_step_.active = false;
            ow_scroll_flips_left_ = 0;
        }
        if (fseq != smooth_last_flip_seq_) {
            smooth_last_flip_seq_ = fseq;
            const auto& cur_ly = page_layers_[(vga.display_start() >> 15) & 1u];
            // True camera-panning steps ALWAYS keep the hero sprite locked at the same screen coordinate
            // (within +/-4px walk-bob); edge-clamped steps move the hero by +/-16px on screen!
            bool hero_screen_locked = false;
            if (cur_ly.valid && smooth_prev_hero_svalid_ && smooth_prev_cam_map_ == map_id) {
                const int dhx = static_cast<int>(cur_ly.hx0) - static_cast<int>(smooth_prev_hero_sx_);
                const int dhy = static_cast<int>(cur_ly.hy0) - static_cast<int>(smooth_prev_hero_sy_);
                hero_screen_locked = (dhx >= -4 && dhx <= 4 && dhy >= -4 && dhy <= 4);
            }

            const bool turbo = (r16(&ram_ptr_[kOrfieldDgroupLin + 0x005Cu]) == 1u);
            if (ow_scroll_flips_left_ > 0u && map_id == 0u && !pal_transition && hero_screen_locked) {
                --ow_scroll_flips_left_;
                smooth_step_.active = true;
                smooth_step_.hero_only = false;
                smooth_step_.dx = ow_scroll_dx_;
                smooth_step_.dy = ow_scroll_dy_;
                smooth_step_.step_frames = turbo ? 1u : static_cast<uint8_t>(g_orfd_walk_speed_mode == 1 ? 2u : 4u);
                smooth_step_.flip_seq = fseq;
                smooth_step_.map_id = map_id;
            } else {
                if (ow_scroll_flips_left_ > 0u && (map_id != 0u || !hero_screen_locked)) {
                    ow_scroll_flips_left_ = 0u;
                }
                const auto& ls = vga.last_scroll();
                // 1) Camera-panning step (Town center):
                //    Clamped camera origin (fn_116_135b_0007) moved by +/-1 tile, hero stayed screen-locked,
                //    and VGA scroll blit matches exact (dcx*16, dcy*16) on this flip.
                const int dcx = (smooth_prev_cam_valid_ && smooth_prev_cam_map_ == map_id)
                                    ? (static_cast<int>(cam_x) - static_cast<int>(smooth_prev_cam_x_))
                                    : 0;
                const int dcy = (smooth_prev_cam_valid_ && smooth_prev_cam_map_ == map_id)
                                    ? (static_cast<int>(cam_y) - static_cast<int>(smooth_prev_cam_y_))
                                    : 0;
                const int adcx = dcx < 0 ? -dcx : dcx;
                const int adcy = dcy < 0 ? -dcy : dcy;
                const bool exact_town_step = (map_id != 0u) && !pal_transition &&
                                             hero_screen_locked &&
                                             (adcx + adcy == 1) &&
                                             (ls.flip_seq == fseq) &&
                                             (ls.dx == dcx * 16) && (ls.dy == dcy * 16);

                // 2) Edge-clamped / Indoor Hero-Glide step (fn_158..161):
                //    Camera is locked (dcx==0 && dcy==0), hero world tile moved by exact +/-1,
                //    and hero sprite moved on screen by exact (dhtx*16, dhty*16) (+/-4px walk-bob)!
                //    Keeps continuous 60Hz sub-pixel velocity across Center <-> Edge <-> Indoor zones!
                const int dhtx = (smooth_prev_cam_valid_ && smooth_prev_cam_map_ == map_id)
                                     ? static_cast<int>(static_cast<int16_t>(hero_tx - smooth_prev_hero_tx_))
                                     : 0;
                const int dhty = (smooth_prev_cam_valid_ && smooth_prev_cam_map_ == map_id)
                                     ? static_cast<int>(static_cast<int16_t>(hero_ty - smooth_prev_hero_ty_))
                                     : 0;
                const int adhtx = dhtx < 0 ? -dhtx : dhtx;
                const int adhty = dhty < 0 ? -dhty : dhty;
                bool exact_edge_hero_step = false;
                if (!exact_town_step && !pal_transition &&
                    cur_ly.valid && smooth_prev_hero_svalid_ && smooth_prev_cam_map_ == map_id &&
                    dcx == 0 && dcy == 0 && (adhtx + adhty == 1)) {
                    const int sdhx = static_cast<int>(cur_ly.hx0) - static_cast<int>(smooth_prev_hero_sx_);
                    const int sdhy = static_cast<int>(cur_ly.hy0) - static_cast<int>(smooth_prev_hero_sy_);
                    const int err_x = sdhx - dhtx * 16;
                    const int err_y = sdhy - dhty * 16;
                    if (err_x >= -4 && err_x <= 4 && err_y >= -4 && err_y <= 4) {
                        exact_edge_hero_step = true;
                    }
                }

                if (exact_town_step) {
                    smooth_step_.active = true;
                    smooth_step_.hero_only = false;
                    smooth_step_.dx = ls.dx;
                    smooth_step_.dy = ls.dy;
                    smooth_step_.step_frames = turbo ? 1u : static_cast<uint8_t>(g_orfd_walk_speed_mode == 1 ? 3u : 5u);
                    smooth_step_.flip_seq = fseq;
                    smooth_step_.map_id = map_id;
                } else if (exact_edge_hero_step) {
                    smooth_step_.active = true;
                    smooth_step_.hero_only = true;
                    smooth_step_.dx = static_cast<int16_t>(dhtx * 16);
                    smooth_step_.dy = static_cast<int16_t>(dhty * 16);
                    smooth_step_.step_frames = turbo ? 1u : static_cast<uint8_t>(g_orfd_walk_speed_mode == 1 ? 3u : 5u);
                    smooth_step_.flip_seq = fseq;
                    smooth_step_.map_id = map_id;
                } else {
                    smooth_step_.active = false;
                    smooth_step_.hero_only = false;
                    smooth_step_.dx = 0;
                    smooth_step_.dy = 0;
                    smooth_step_.step_frames = 1u;
                    smooth_step_.flip_seq = fseq;
                    smooth_step_.map_id = map_id;
                }
            }
            smooth_prev_cam_x_ = cam_x;
            smooth_prev_cam_y_ = cam_y;
            smooth_prev_hero_tx_ = hero_tx;
            smooth_prev_hero_ty_ = hero_ty;
            smooth_prev_cam_map_ = map_id;
            smooth_prev_cam_valid_ = true;
            if (cur_ly.valid) {
                smooth_prev_hero_sx_ = cur_ly.hx0;
                smooth_prev_hero_sy_ = cur_ly.hy0;
                smooth_prev_hero_svalid_ = true;
            } else {
                smooth_prev_hero_svalid_ = false;
            }
        } else {
            if (!smooth_prev_cam_valid_ || smooth_prev_cam_map_ != map_id) {
                smooth_prev_cam_x_ = cam_x;
                smooth_prev_cam_y_ = cam_y;
                smooth_prev_hero_tx_ = hero_tx;
                smooth_prev_hero_ty_ = hero_ty;
                smooth_prev_cam_map_ = map_id;
                smooth_prev_cam_valid_ = true;
                smooth_prev_hero_svalid_ = false;
            }
            if (!smooth_prev_hero_svalid_) {
                const auto& cur_ly = page_layers_[(vga.display_start() >> 15) & 1u];
                if (cur_ly.valid) {
                    smooth_prev_hero_sx_ = cur_ly.hx0;
                    smooth_prev_hero_sy_ = cur_ly.hy0;
                    smooth_prev_hero_svalid_ = true;
                }
            }
        }
    } else {
        smooth_step_.active = false;
        ow_scroll_flips_left_ = 0;
        smooth_prev_cam_valid_ = false;
        smooth_prev_hero_svalid_ = false;
        smooth_prev_pal_valid_ = false;
    }

    if (host.present_frame) {
        host.present_frame(vga, virtual_tick_count);
        vga.clear_dirty();
        vga.clear_dirty_rows();
    }
    const uint64_t after = host.now_us ? host.now_us() : 0;
    last_tick_us_ = after;
    pace_last_present_us_ = after;
    pace_last_vga_seq_ = g_orfd_vga_write_seq;
    pace_last_io_seq_ = io_activity_seq_;
    pace_idle_yields_ = 0;
    pace_pending_present_ = false;
    vb_in_retrace_ = true;
    vb_saw_active_ = false;
}

void Machine::fire_60hz_tick(bool at_clean_boundary) {
    run_60hz_timer_and_input(at_clean_boundary);
    if (cpu.halt_module || quit_after_snapshot_) return;
    flush_present();
}

uint8_t Machine::io_in8(uint16_t port) {
    if (port == 0x3DA) {
        (void)vga.port_in8(0x3DA); // reset VGA attribute flip-flop
        if (in_timer_cb_) {
            return 0x09u;
        }
        if (vb_in_retrace_) {
            vb_in_retrace_ = false;
            return 0x09u;
        }
        if (!vb_saw_active_) {
            vb_saw_active_ = true;
            return 0x00u;
        }
        vb_saw_active_ = false;
        if (!deterministic_mode && pace_pending_present_) {
            // Flush deferred present immediately on flip_page (0x1897) VBlank wait —
            // displays newly flipped page on THIS exact VSync with zero double-wait!
            flush_present();
            return 0x09u;
        }
        vb_in_retrace_ = true;
        poll_yield(true);
        return 0x09u;
    }
    if (port >= 0x3C0 && port <= 0x3DF) return vga.port_in8(port);
    return 0xFFu;
}

uint16_t Machine::io_in16(uint16_t port) {
    const uint8_t lo = io_in8(port);
    const uint8_t hi = io_in8(static_cast<uint16_t>(port + 1));
    return static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
}

void Machine::io_out8(uint16_t port, uint8_t val) {
    if (port >= 0x3C0 && port <= 0x3DF) vga.port_out8(port, val);
}

void Machine::io_out16(uint16_t port, uint16_t val) {
    if (port >= 0x3C0 && port <= 0x3DF) vga.port_out16(port, val);
}

void Machine::handle_int(uint8_t vector) {
    switch (vector) {
        case 0x21: int21_dos(); break;
        case 0x67: int67_ems(); break;
        case 0xF0: intf0_cdda(); break;
        case 0xF1: intf1_timer(); break;
        case 0xF2: intf2_sfx(); break;
        case 0x33: int33_mouse(); break;
        case 0x10: break; // VGA already initialized in Mode 12h 640x400
        case 0x11: cpu.set_ax(0x0021); break; // Equipment list
        case 0x12: cpu.set_ax(640); break;    // 640 KB conventional memory
        case 0x16:
            if (cpu.ah() == 0x01) { cpu.zf = (r16(&ram[0x03EE]) == 0); }
            else if (cpu.ah() == 0x00) { poll_yield(true); cpu.set_ax(0x1C0D); }
            break;
        default:
            log_msg("Unhandled INT 0x" + ([](uint8_t v){ char b[8]; std::snprintf(b, sizeof(b), "%02X", v); return std::string(b); })(vector));
            break;
    }
}

// --- EMS 4.0 (INT 67h) ---
int Machine::ems_alloc_pages(int num_pages) {
    if (num_pages <= 0) return -1;
    int handle = -1;
    for (int h = 1; h < kMaxEmsHandles; ++h) {
        if (!ems_handles_[h].in_use) { handle = h; break; }
    }
    if (handle < 0) return -1;
    std::vector<int> pages;
    pages.reserve(static_cast<size_t>(num_pages));
    for (int p = 0; p < kMaxEmsPages && static_cast<int>(pages.size()) < num_pages; ++p) {
        if (!ems_page_used_[p]) pages.push_back(p);
    }
    if (static_cast<int>(pages.size()) < num_pages) return -1;
    for (int p : pages) {
        ems_page_used_[p] = true;
        std::memset(ems_storage_.data() + static_cast<size_t>(p) * 16384u, 0, 16384u);
    }
    ems_handles_[handle].in_use = true;
    ems_handles_[handle].physical_pages = std::move(pages);
    return handle;
}

void Machine::ems_free_handle(int handle) {
    if (handle <= 0 || handle >= kMaxEmsHandles || !ems_handles_[handle].in_use) return;
    for (int p : ems_handles_[handle].physical_pages) {
        ems_page_used_[p] = false;
        for (int& w : ems_window_) { if (w == p) w = -1; }
    }
    ems_handles_[handle].physical_pages.clear();
    ems_handles_[handle].in_use = false;
    refresh_ems_ptrs();
}

uint8_t* Machine::ems_handle_page_ptr(int handle, int logical_page) {
    if (handle <= 0 || handle >= kMaxEmsHandles || !ems_handles_[handle].in_use) return nullptr;
    auto& pages = ems_handles_[handle].physical_pages;
    if (logical_page < 0 || logical_page >= static_cast<int>(pages.size())) return nullptr;
    return ems_storage_.data() + static_cast<size_t>(pages[logical_page]) * 16384u;
}

uint8_t Machine::ems_read8(uint16_t frame_off) const {
    const int slot = (frame_off >> 14) & 3;
    const int phys = ems_window_[slot];
    if (phys < 0 || phys >= kMaxEmsPages) return 0;
    return ems_storage_[static_cast<size_t>(phys) * 16384u + (frame_off & 0x3FFFu)];
}

void Machine::ems_write8(uint16_t frame_off, uint8_t val) {
    const int slot = (frame_off >> 14) & 3;
    const int phys = ems_window_[slot];
    if (phys < 0 || phys >= kMaxEmsPages) return;
    ems_storage_[static_cast<size_t>(phys) * 16384u + (frame_off & 0x3FFFu)] = val;
}

void Machine::int67_ems() {
    ++io_activity_seq_;
    switch (cpu.ah()) {
        case 0x40: // Get Status
            cpu.set_ah(0x00);
            break;
        case 0x41: // Get Page Frame Segment
            cpu.set_bx(kEmsFrameSeg);
            cpu.set_ah(0x00);
            break;
        case 0x42: { // Get Unallocated Page Count
            uint16_t free_cnt = 0;
            for (bool used : ems_page_used_) if (!used) ++free_cnt;
            cpu.set_bx(free_cnt);
            cpu.set_dx(kMaxEmsPages);
            cpu.set_ah(0x00);
            break;
        }
        case 0x43: { // Allocate Pages (BX = count -> DX = handle)
            const int h = ems_alloc_pages(cpu.bx());
            if (h < 0) { cpu.set_ah(0x87); }
            else { cpu.set_dx(static_cast<uint16_t>(h)); cpu.set_ah(0x00); }
            break;
        }
        case 0x44: { // Map Logical Page (AL = phys 0..3, BX = logical, DX = handle)
            const int phys_slot = cpu.al() & 3;
            const uint16_t logical = cpu.bx();
            const int handle = cpu.dx();
            if (logical == 0xFFFF) {
                ems_window_[phys_slot] = -1;
                refresh_ems_ptrs();
                cpu.set_ah(0x00);
            } else if (handle > 0 && handle < kMaxEmsHandles && ems_handles_[handle].in_use &&
                       logical < ems_handles_[handle].physical_pages.size()) {
                ems_window_[phys_slot] = ems_handles_[handle].physical_pages[logical];
                refresh_ems_ptrs();
                cpu.set_ah(0x00);
            } else {
                cpu.set_ah(0x8A);
            }
            break;
        }
        case 0x45: // Deallocate Handle (DX)
            ems_free_handle(cpu.dx());
            cpu.set_ah(0x00);
            break;
        case 0x46: // Get EMS Version
            cpu.set_ax(0x0040);
            break;
        case 0x47: // Save Page Map
            ems_saved_window_ = ems_window_;
            cpu.set_ah(0x00);
            break;
        case 0x48: // Restore Page Map
            ems_window_ = ems_saved_window_;
            refresh_ems_ptrs();
            cpu.set_ah(0x00);
            break;
        case 0x4E: // Get/Set Page Map (AL=0 get, 1 set, 2 get&set, 3 size)
            if (cpu.al() == 0x03) {
                cpu.set_ax(0x0010); // 16 bytes
            } else if (cpu.al() == 0x00) {
                for (int i = 0; i < 4; ++i) mem_w32(cpu.es, static_cast<uint16_t>(cpu.di() + i * 4), static_cast<uint32_t>(ems_window_[i]));
                cpu.set_ah(0x00);
            } else if (cpu.al() == 0x01) {
                for (int i = 0; i < 4; ++i) ems_window_[i] = static_cast<int>(mem_r32(cpu.ds, static_cast<uint16_t>(cpu.si() + i * 4)));
                refresh_ems_ptrs();
                cpu.set_ah(0x00);
            } else if (cpu.al() == 0x02) {
                std::array<int, 4> old = ems_window_;
                for (int i = 0; i < 4; ++i) ems_window_[i] = static_cast<int>(mem_r32(cpu.ds, static_cast<uint16_t>(cpu.si() + i * 4)));
                refresh_ems_ptrs();
                for (int i = 0; i < 4; ++i) mem_w32(cpu.es, static_cast<uint16_t>(cpu.di() + i * 4), static_cast<uint32_t>(old[i]));
                cpu.set_ah(0x00);
            } else {
                cpu.set_ah(0x8F);
            }
            break;
        default:
            cpu.set_ah(0x84);
            break;
    }
}

// --- Custom APPARE HAL Interrupts ---
void Machine::intf0_cdda() {
    if (cpu.ax() == 0) {
        audio.play_cd_track(cpu.dx());
    } else {
        audio.stop_cd_track();
    }
}

void Machine::intf1_timer() {
    if (cpu.ah() == 0x00) {
        // Register callback ES:DX at CX Hz -> return handle (1..8) in AX
        for (size_t i = 0; i < timers_.size(); ++i) {
            if (!timers_[i].active) {
                timers_[i].active = true;
                timers_[i].cs = cpu.es;
                timers_[i].ip = cpu.dx();
                timers_[i].freq_hz = cpu.cx() ? cpu.cx() : 60;
                timers_[i].accum = 0;
                cpu.set_ax(static_cast<uint16_t>(i + 1));
                return;
            }
        }
        cpu.set_ax(0);
    } else if (cpu.ah() == 0x02) {
        cpu.set_ax(60);
    } else {
        // Unregister handle BX
        const uint16_t h = cpu.bx();
        if (h >= 1 && h <= timers_.size()) timers_[h - 1].active = false;
    }
}

void Machine::intf2_sfx() {
    switch (cpu.ah()) {
        case 0x00:
            sfx_cb_cs_ = cpu.es;
            sfx_cb_ip_ = cpu.bx();
            break;
        case 0x01:
            sfx_cb_cs_ = sfx_cb_ip_ = 0;
            audio.stop_sfx();
            break;
        case 0x02: {
            // ES:BX = 32-bit byte offset in WAV1..4 EMS bank; DX:CX = 32-bit byte length
            const uint32_t off = (static_cast<uint32_t>(cpu.es) << 16) | cpu.bx();
            const uint32_t len = (static_cast<uint32_t>(cpu.dx()) << 16) | cpu.cx();
            audio.play_sfx_slice(off, len, 11111);
            break;
        }
        default:
            audio.stop_sfx();
            break;
    }
}

void Machine::int33_mouse() {
    // Minimal mouse stub: report no mouse installed so keyboard/gamepad path is authoritative
    if (cpu.ax() == 0x0000) {
        cpu.set_ax(0x0000);
        cpu.set_bx(0x0000);
    } else if (cpu.ax() == 0x0003) {
        cpu.set_bx(0); cpu.set_cx(0); cpu.set_dx(0);
    }
}

// --- DOS Heap Allocator (INT 21h AH=48h/49h/4Ah) ---
uint16_t Machine::dos_alloc_paragraphs(uint16_t paragraphs, uint16_t& max_avail) {
    max_avail = 0;
    for (size_t i = 0; i < heap_blocks_.size(); ++i) {
        if (!heap_blocks_[i].allocated) {
            if (heap_blocks_[i].paragraphs > max_avail) max_avail = heap_blocks_[i].paragraphs;
            if (heap_blocks_[i].paragraphs >= paragraphs) {
                const uint16_t seg = heap_blocks_[i].seg;
                const uint16_t rem = static_cast<uint16_t>(heap_blocks_[i].paragraphs - paragraphs);
                heap_blocks_[i].paragraphs = paragraphs;
                heap_blocks_[i].allocated = true;
                if (rem > 0) {
                    heap_blocks_.insert(heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1),
                                        DosHeapBlock{static_cast<uint16_t>(seg + paragraphs), rem, false});
                }
                return seg;
            }
        }
    }
    return 0;
}

bool Machine::dos_free_segment(uint16_t seg) {
    for (size_t i = 0; i < heap_blocks_.size(); ++i) {
        if (heap_blocks_[i].seg == seg && heap_blocks_[i].allocated) {
            heap_blocks_[i].allocated = false;
            // Coalesce adjacent free blocks
            if (i + 1 < heap_blocks_.size() && !heap_blocks_[i + 1].allocated) {
                heap_blocks_[i].paragraphs = static_cast<uint16_t>(heap_blocks_[i].paragraphs + heap_blocks_[i + 1].paragraphs);
                heap_blocks_.erase(heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1));
            }
            if (i > 0 && !heap_blocks_[i - 1].allocated) {
                heap_blocks_[i - 1].paragraphs = static_cast<uint16_t>(heap_blocks_[i - 1].paragraphs + heap_blocks_[i].paragraphs);
                heap_blocks_.erase(heap_blocks_.begin() + static_cast<ptrdiff_t>(i));
            }
            return true;
        }
    }
    return false;
}

bool Machine::dos_resize_segment(uint16_t seg, uint16_t new_paragraphs, uint16_t& max_avail) {
    for (size_t i = 0; i < heap_blocks_.size(); ++i) {
        if (heap_blocks_[i].seg == seg && heap_blocks_[i].allocated) {
            // Merge trailing free block if any
            uint16_t avail = heap_blocks_[i].paragraphs;
            if (i + 1 < heap_blocks_.size() && !heap_blocks_[i + 1].allocated) {
                avail = static_cast<uint16_t>(avail + heap_blocks_[i + 1].paragraphs);
            }
            max_avail = avail;
            if (new_paragraphs > avail) return false;
            const uint16_t rem = static_cast<uint16_t>(avail - new_paragraphs);
            heap_blocks_[i].paragraphs = new_paragraphs;
            if (i + 1 < heap_blocks_.size() && !heap_blocks_[i + 1].allocated) {
                if (rem == 0) heap_blocks_.erase(heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1));
                else {
                    heap_blocks_[i + 1].seg = static_cast<uint16_t>(seg + new_paragraphs);
                    heap_blocks_[i + 1].paragraphs = rem;
                }
            } else if (rem > 0) {
                heap_blocks_.insert(heap_blocks_.begin() + static_cast<ptrdiff_t>(i + 1),
                                    DosHeapBlock{static_cast<uint16_t>(seg + new_paragraphs), rem, false});
            }
            return true;
        }
    }
    max_avail = 0;
    return false;
}

std::string Machine::resolve_dos_path(const std::string& dos_path, bool for_write) const {
    const std::string name = normalize_name(dos_path);
    if (name == "EMMXXXX0") return "EMMXXXX0";
    // Save files go to writable save_dir
    if (name.rfind("APPARE", 0) == 0 && name.size() >= 10 && name.substr(name.size() - 4) == ".SAV") {
        std::string p_save = save_dir + "/" + name;
        if (for_write) return p_save;
        if (std::FILE* f = std::fopen(p_save.c_str(), "rb")) { std::fclose(f); return p_save; }
        // Fallback: check lowercase in save_dir, then readonly data_dir
        std::string lo = name;
        for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        std::string p_save_lo = save_dir + "/" + lo;
        if (std::FILE* f = std::fopen(p_save_lo.c_str(), "rb")) { std::fclose(f); return p_save_lo; }
        std::string p_data = data_dir + "/" + name;
        if (std::FILE* f = std::fopen(p_data.c_str(), "rb")) { std::fclose(f); return p_data; }
        return p_save;
    }
    // Regular read-only game files: O(1) lookup against cached data_dir listing
    // eliminates failed VitaFS stat/open syscalls for optional override *.GEM files.
    const DataDirCache& dc = dir_cache(this);
    if (!for_write && dc.scanned) {
        auto it = dc.files.find(name);
        return (it != dc.files.end()) ? it->second : std::string();
    }
    std::string p1 = data_dir + "/" + name;
    if (std::FILE* f = std::fopen(p1.c_str(), "rb")) { std::fclose(f); return p1; }
    std::string lo = name;
    for (char& c : lo) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return data_dir + "/" + lo;
}

void Machine::close_module_files() {
    for (size_t i = 6; i < dos_files_.size(); ++i) {
        if (dos_files_[i]) {
            std::fclose(dos_files_[i]);
            dos_files_[i] = nullptr;
            if (!dos_atomic_tmp_[i].empty() && !dos_atomic_dst_[i].empty()) {
                if (std::rename(dos_atomic_tmp_[i].c_str(), dos_atomic_dst_[i].c_str()) != 0) {
                    std::remove(dos_atomic_dst_[i].c_str());
                    std::rename(dos_atomic_tmp_[i].c_str(), dos_atomic_dst_[i].c_str());
                }
                dos_atomic_tmp_[i].clear();
                dos_atomic_dst_[i].clear();
            }
        }
    }
}

void Machine::int21_dos() {
    ++io_activity_seq_;
    auto read_asciiz = [&](uint16_t seg, uint16_t off) -> std::string {
        std::string s;
        for (int i = 0; i < 256; ++i) {
            uint8_t ch = mem_r8(seg, static_cast<uint16_t>(off + i));
            if (ch == 0) break;
            s.push_back(static_cast<char>(ch));
        }
        return s;
    };

    switch (cpu.ah()) {
        case 0x1A: // Set DTA
            dta_seg_ = cpu.ds;
            dta_off_ = cpu.dx();
            break;
        case 0x2C: { // Get System Time
            uint8_t h = 12, m = 0, s = 0, cs = 0;
            if (host.get_rtc && host.get_rtc(h, m, s, cs)) {
                // deterministic override
            } else {
                std::time_t t = std::time(nullptr);
                std::tm lt{};
                localtime_r(&t, &lt);
                h = static_cast<uint8_t>(lt.tm_hour);
                m = static_cast<uint8_t>(lt.tm_min);
                s = static_cast<uint8_t>(lt.tm_sec);
                cs = static_cast<uint8_t>((virtual_tick_count * 17) % 100);
            }
            cpu.set_ch(h); cpu.set_cl(m); cpu.set_dh(s); cpu.set_dl(cs);
            break;
        }
        case 0x2A: { // Get System Date
            uint16_t yr = 1996;
            uint8_t mo = 12, da = 12, wd = 4;
            if (host.get_date && host.get_date(yr, mo, da, wd)) {
                // host RTC date
            } else if (!deterministic_mode) {
                std::time_t t = std::time(nullptr);
                std::tm lt{};
                localtime_r(&t, &lt);
                yr = static_cast<uint16_t>(lt.tm_year + 1900);
                mo = static_cast<uint8_t>(lt.tm_mon + 1);
                da = static_cast<uint8_t>(lt.tm_mday);
                wd = static_cast<uint8_t>(lt.tm_wday);
            }
            cpu.set_cx(yr); cpu.set_dh(mo); cpu.set_dl(da); cpu.set_al(wd);
            break;
        }
        case 0x30: // DOS Version
            cpu.set_ax(0x0005); cpu.set_bx(0); cpu.set_cx(0);
            break;
        case 0x3C: { // Create File (uses atomic .tmp -> rename for APPARE*.SAV!)
            const std::string dos_name = read_asciiz(cpu.ds, cpu.dx());
            const std::string path = resolve_dos_path(dos_name, true);
            const std::string norm = normalize_name(dos_name);
            const bool is_save = (norm.rfind("APPARE", 0) == 0 && norm.size() >= 10 &&
                                  norm.substr(norm.size() - 4) == ".SAV");
            const std::string open_path = is_save ? (path + ".tmp") : path;
            std::FILE* f = std::fopen(open_path.c_str(), "w+b");
            if (!f) { cpu.cf = true; cpu.set_ax(0x05); return; }
            for (size_t h = 6; h < dos_files_.size(); ++h) {
                if (!dos_files_[h]) {
                    dos_files_[h] = f;
                    if (is_save) {
                        dos_atomic_tmp_[h] = open_path;
                        dos_atomic_dst_[h] = path;
                    } else {
                        dos_atomic_tmp_[h].clear();
                        dos_atomic_dst_[h].clear();
                    }
                    cpu.cf = false;
                    cpu.set_ax(static_cast<uint16_t>(h));
                    return;
                }
            }
            std::fclose(f);
            cpu.cf = true; cpu.set_ax(0x04);
            break;
        }
        case 0x3D: { // Open File
            const std::string dos_name = read_asciiz(cpu.ds, cpu.dx());
            const std::string path = resolve_dos_path(dos_name, (cpu.al() & 3) != 0);
            if (trace_io) log_msg("INT21 3D open '" + dos_name + "' -> '" + path + "'");
            if (path == "EMMXXXX0") {
                // Virtual EMS device handle 63
                cpu.cf = false;
                cpu.set_ax(63);
                return;
            }
            if (path.empty()) { cpu.cf = true; cpu.set_ax(0x02); return; }
            const char* mode = ((cpu.al() & 3) == 0) ? "rb" : "r+b";
            std::FILE* f = std::fopen(path.c_str(), mode);
            if (!f) { cpu.cf = true; cpu.set_ax(0x02); return; }
            for (size_t h = 6; h < dos_files_.size(); ++h) {
                if (!dos_files_[h]) {
                    dos_files_[h] = f;
                    cpu.cf = false;
                    cpu.set_ax(static_cast<uint16_t>(h));
                    return;
                }
            }
            std::fclose(f);
            cpu.cf = true; cpu.set_ax(0x04);
            break;
        }
        case 0x3E: { // Close File (atomically commits pending .SAV temp file!)
            const uint16_t h = cpu.bx();
            if (h == 63) { cpu.cf = false; return; } // EMMXXXX0
            if (h == static_cast<uint16_t>(or_dat_dos_handle_)) { cpu.cf = false; return; }
            if (h < dos_files_.size() && dos_files_[h]) {
                std::fclose(dos_files_[h]);
                dos_files_[h] = nullptr;
                if (!dos_atomic_tmp_[h].empty() && !dos_atomic_dst_[h].empty()) {
                    if (std::rename(dos_atomic_tmp_[h].c_str(), dos_atomic_dst_[h].c_str()) != 0) {
                        std::remove(dos_atomic_dst_[h].c_str());
                        if (std::rename(dos_atomic_tmp_[h].c_str(), dos_atomic_dst_[h].c_str()) != 0) {
                            log_msg("WARNING: atomic save rename failed for " + dos_atomic_dst_[h]);
                        }
                    }
                    dos_atomic_tmp_[h].clear();
                    dos_atomic_dst_[h].clear();
                }
                cpu.cf = false;
            } else {
                cpu.cf = true; cpu.set_ax(0x06);
            }
            break;
        }
        case 0x3F: { // Read File (BX=handle, CX=count, DS:DX=buf)
            const uint16_t h = cpu.bx();
            const uint16_t want = cpu.cx();
            const uint32_t lin = (static_cast<uint32_t>(cpu.ds) << 4) + cpu.dx();
            const bool no_seg_wrap = (static_cast<uint32_t>(cpu.dx()) + want <= 0x10000u);
            const bool direct_ram = (lin + want <= 0xA0000u) && no_seg_wrap;
            const bool direct_ems = (lin >= 0xD0000u && lin + want <= 0xE0000u) && no_seg_wrap;

            auto copy_to_ems = [&](const uint8_t* src, uint32_t n) {
                uint32_t dst_off = lin - 0xD0000u;
                uint32_t done = 0;
                while (done < n) {
                    const uint32_t slot = (dst_off >> 14) & 3u;
                    const uint32_t in_page = dst_off & 0x3FFFu;
                    const uint32_t chunk = std::min<uint32_t>(n - done, 0x4000u - in_page);
                    if (uint8_t* ep = ems_slot_ptrs_[slot]) {
                        std::memcpy(ep + in_page, src + done, chunk);
                    }
                    dst_off += chunk;
                    done += chunk;
                }
            };

            // Fast zero-I/O RAM path for persistent OR.DAT handle 5 (once async Core-2 preload finishes)!
            DataDirCache& dc = dir_cache(this);
            if (h == static_cast<uint16_t>(or_dat_dos_handle_) && dc.or_dat_ready.load(std::memory_order_acquire)) {
                const uint32_t total = static_cast<uint32_t>(dc.or_dat_mem.size());
                const uint32_t avail = (dc.or_dat_pos < total) ? (total - dc.or_dat_pos) : 0u;
                const uint32_t got = std::min<uint32_t>(want, avail);
                const uint8_t* src = dc.or_dat_mem.data() + dc.or_dat_pos;
                if (direct_ram) {
                    if (got > 0) std::memcpy(&ram[lin], src, got);
                } else if (direct_ems) {
                    if (got > 0) copy_to_ems(src, got);
                } else {
                    for (uint32_t i = 0; i < got; ++i) {
                        mem_w8(cpu.ds, static_cast<uint16_t>(cpu.dx() + i), src[i]);
                    }
                }
                dc.or_dat_pos += got;
                cpu.cf = false;
                cpu.set_ax(static_cast<uint16_t>(got));
                break;
            }

            if (h >= dos_files_.size() || !dos_files_[h]) { cpu.cf = true; cpu.set_ax(0x06); return; }
            size_t got = 0;
            if (direct_ram) {
                got = std::fread(&ram[lin], 1, want, dos_files_[h]);
            } else if (direct_ems) {
                std::vector<uint8_t> tmp(want);
                got = std::fread(tmp.data(), 1, want, dos_files_[h]);
                if (got > 0) copy_to_ems(tmp.data(), static_cast<uint32_t>(got));
            } else {
                std::vector<uint8_t> tmp(want);
                got = std::fread(tmp.data(), 1, want, dos_files_[h]);
                for (size_t i = 0; i < got; ++i) {
                    mem_w8(cpu.ds, static_cast<uint16_t>(cpu.dx() + i), tmp[i]);
                }
            }
            if (h == static_cast<uint16_t>(or_dat_dos_handle_)) {
                dc.or_dat_pos += static_cast<uint32_t>(got);
            }
            cpu.cf = false;
            cpu.set_ax(static_cast<uint16_t>(got));
            break;
        }
        case 0x40: { // Write File (BX=handle, CX=count, DS:DX=buf)
            const uint16_t h = cpu.bx();
            if (h == 1 || h == 2) { cpu.cf = false; cpu.set_ax(cpu.cx()); return; } // stdout/stderr
            if (h >= dos_files_.size() || !dos_files_[h]) { cpu.cf = true; cpu.set_ax(0x06); return; }
            const uint16_t count = cpu.cx();
            std::vector<uint8_t> tmp(count);
            for (size_t i = 0; i < count; ++i) {
                tmp[i] = mem_r8(cpu.ds, static_cast<uint16_t>(cpu.dx() + i));
            }
            const size_t written = std::fwrite(tmp.data(), 1, count, dos_files_[h]);
            std::fflush(dos_files_[h]);
            cpu.cf = false;
            cpu.set_ax(static_cast<uint16_t>(written));
            break;
        }
        case 0x42: { // Seek File (AL=whence, BX=handle, CX:DX=offset -> DX:AX=new pos)
            const uint16_t h = cpu.bx();
            const int32_t off = static_cast<int32_t>((static_cast<uint32_t>(cpu.cx()) << 16) | cpu.dx());
            DataDirCache& dc = dir_cache(this);
            if (h == static_cast<uint16_t>(or_dat_dos_handle_) && dc.or_dat_ready.load(std::memory_order_acquire)) {
                const int64_t total = static_cast<int64_t>(dc.or_dat_mem.size());
                int64_t base = 0;
                if (cpu.al() == 1) base = static_cast<int64_t>(dc.or_dat_pos);
                else if (cpu.al() == 2) base = total;
                const int64_t target = base + static_cast<int64_t>(off);
                if (target < 0) { cpu.cf = true; cpu.set_ax(0x01); return; }
                dc.or_dat_pos = static_cast<uint32_t>(target);
                cpu.cf = false;
                cpu.set_ax(static_cast<uint16_t>(dc.or_dat_pos & 0xFFFFu));
                cpu.set_dx(static_cast<uint16_t>(dc.or_dat_pos >> 16));
                break;
            }
            if (h >= dos_files_.size() || !dos_files_[h]) { cpu.cf = true; cpu.set_ax(0x06); return; }
            const int whence = (cpu.al() == 0) ? SEEK_SET : (cpu.al() == 1 ? SEEK_CUR : SEEK_END);
            if (std::fseek(dos_files_[h], off, whence) != 0) { cpu.cf = true; cpu.set_ax(0x01); return; }
            const uint32_t pos = static_cast<uint32_t>(std::ftell(dos_files_[h]));
            if (h == static_cast<uint16_t>(or_dat_dos_handle_)) {
                dc.or_dat_pos = pos;
            }
            cpu.cf = false;
            cpu.set_ax(static_cast<uint16_t>(pos & 0xFFFFu));
            cpu.set_dx(static_cast<uint16_t>(pos >> 16));
            break;
        }
        case 0x48: { // Allocate Memory (BX = paragraphs)
            uint16_t max_avail = 0;
            const uint16_t seg = dos_alloc_paragraphs(cpu.bx(), max_avail);
            if (trace_io) {
                char b[96]; std::snprintf(b, sizeof(b), "INT21 48 alloc bx=0x%04x -> seg=0x%04x (max=0x%04x)", cpu.bx(), seg, max_avail);
                log_msg(b);
            }
            if (seg == 0) { cpu.cf = true; cpu.set_ax(0x08); cpu.set_bx(max_avail); }
            else { cpu.cf = false; cpu.set_ax(seg); }
            break;
        }
        case 0x49: { // Free Memory (ES = seg)
            if (dos_free_segment(cpu.es)) { cpu.cf = false; }
            else { cpu.cf = true; cpu.set_ax(0x09); }
            break;
        }
        case 0x4A: { // Resize Memory Block (ES = seg, BX = new paragraphs)
            uint16_t max_avail = 0;
            const bool ok = dos_resize_segment(cpu.es, cpu.bx(), max_avail);
            if (trace_io) {
                char b[96]; std::snprintf(b, sizeof(b), "INT21 4A resize es=0x%04x bx=0x%04x -> ok=%d (max=0x%04x)", cpu.es, cpu.bx(), ok?1:0, max_avail);
                log_msg(b);
            }
            if (ok) { cpu.cf = false; }
            else { cpu.cf = true; cpu.set_ax(0x08); cpu.set_bx(max_avail); }
            break;
        }
        case 0x4C: // Exit Process
            cpu.exit_code = cpu.al();
            cpu.halt_module = true;
            break;
        default:
            log_msg("Unhandled INT 21h AH=0x" + ([](uint8_t v){ char b[8]; std::snprintf(b, sizeof(b), "%02X", v); return std::string(b); })(cpu.ah()));
            cpu.cf = true;
            cpu.set_ax(0x01);
            break;
    }
}

void Machine::call_far_indirect(uint16_t target_cs, uint16_t target_ip, uint16_t ret_cs, uint16_t ret_ip) {
    push16(ret_cs);
    push16(ret_ip);
    if (!active_module || !active_module->dispatch) {
        cpu.halt_module = true;
        return;
    }
    if (!active_module->dispatch(*this, target_cs, target_ip)) {
        const uint32_t key = (static_cast<uint32_t>(target_cs) << 16) | target_ip;
        if (!logged_missing_targets_[key]) {
            logged_missing_targets_[key] = true;
            char buf[160];
            std::snprintf(buf, sizeof(buf), "MISSING_ENTRY module=%s cs=0x%04x ip=0x%04x rel_lin=0x%05x",
                          active_module->name, target_cs, target_ip,
                          static_cast<unsigned>(((static_cast<uint32_t>(target_cs - kLoadSeg) << 4) + target_ip)));
            log_msg(buf);
        }
        cpu.halt_module = true;
    }
}

void Machine::call_near_indirect(uint16_t target_ip, uint16_t ret_ip) {
    push16(ret_ip);
    if (!active_module || !active_module->dispatch) {
        cpu.halt_module = true;
        return;
    }
    if (!active_module->dispatch(*this, cpu.cs, target_ip)) {
        const uint32_t key = (static_cast<uint32_t>(cpu.cs) << 16) | target_ip;
        if (!logged_missing_targets_[key]) {
            logged_missing_targets_[key] = true;
            char buf[160];
            std::snprintf(buf, sizeof(buf), "MISSING_ENTRY module=%s cs=0x%04x ip=0x%04x rel_lin=0x%05x",
                          active_module->name, cpu.cs, target_ip,
                          static_cast<unsigned>(((static_cast<uint32_t>(cpu.cs - kLoadSeg) << 4) + target_ip)));
            log_msg(buf);
        }
        cpu.halt_module = true;
    }
}

void Machine::jump_dispatch(uint16_t target_cs, uint16_t target_ip) {
    cpu.cs = target_cs;
    cpu.ip = target_ip;
    cpu.dispatch_redirect = true;
}

// --- Accelerated REP MOVSB/W & REP STOSB/W (50x faster VGA scrolls, tile blits, screen clears) ---
void Machine::rep_movsb(uint16_t src_seg) {
    const uint16_t cx = cpu.cx();
    if (cx == 0) return;
    const bool df = cpu.df;
    const uint16_t si = cpu.si();
    const uint16_t di = cpu.di();
    const bool no_off_wrap = !df
        ? (static_cast<uint32_t>(si) + cx <= 0x10000u && static_cast<uint32_t>(di) + cx <= 0x10000u)
        : (static_cast<uint32_t>(si) + 1u >= cx && static_cast<uint32_t>(di) + 1u >= cx);
    if (no_off_wrap) {
        const uint32_t s_base = static_cast<uint32_t>(src_seg) << 4;
        const uint32_t d_base = static_cast<uint32_t>(cpu.es) << 4;
        const uint32_t s_lin = s_base + si;
        const uint32_t d_lin = d_base + di;
        const uint32_t s0 = df ? (s_lin + 1u - cx) : s_lin;
        const uint32_t d0 = df ? (d_lin + 1u - cx) : d_lin;
        const uint32_t s1 = s0 + cx;
        const uint32_t d1 = d0 + cx;
        if (s1 <= 0x100000u && d1 <= 0x100000u) {
            bool done = false;
            if (s0 >= 0xA0000u && s1 <= 0xB0000u && d0 >= 0xA0000u && d1 <= 0xB0000u) {
                done = vga.fast_copy_vram_to_vram(static_cast<uint16_t>(s_lin - 0xA0000u),
                                                  static_cast<uint16_t>(d_lin - 0xA0000u), cx, df);
            } else if (s1 <= 0xA0000u && d1 <= 0xA0000u) {
                const bool non_rle = !df ? (d0 <= s0 || d0 >= s1) : (d0 >= s0 || s0 >= d1);
                if (non_rle) {
                    std::memmove(ram_ptr_ + d0, ram_ptr_ + s0, cx);
                    done = true;
                }
            } else if (!df && s1 <= 0xA0000u && d0 >= 0xA0000u && d1 <= 0xB0000u) {
                done = vga.fast_copy_ram_to_vram(ram_ptr_ + s0, static_cast<uint16_t>(d0 - 0xA0000u), cx, false);
            } else if (!df && s0 >= 0xA0000u && s1 <= 0xB0000u && d1 <= 0xA0000u) {
                done = vga.fast_copy_vram_to_ram(static_cast<uint16_t>(s0 - 0xA0000u), ram_ptr_ + d0, cx, false);
            } else if (!df && s0 >= 0xD0000u && s1 <= 0xE0000u && ((s0 & 0x3FFFu) + cx <= 0x4000u)) {
                const uint8_t* ep = ems_slot_ptrs_[((s0 - 0xD0000u) >> 14) & 3u];
                if (ep) {
                    const uint8_t* sp = ep + (s0 & 0x3FFFu);
                    if (d1 <= 0xA0000u) {
                        std::memcpy(ram_ptr_ + d0, sp, cx);
                        done = true;
                    } else if (d0 >= 0xA0000u && d1 <= 0xB0000u) {
                        done = vga.fast_copy_ram_to_vram(sp, static_cast<uint16_t>(d0 - 0xA0000u), cx, false);
                    }
                }
            } else if (!df && s1 <= 0xA0000u && d0 >= 0xD0000u && d1 <= 0xE0000u && ((d0 & 0x3FFFu) + cx <= 0x4000u)) {
                uint8_t* ep = ems_slot_ptrs_[((d0 - 0xD0000u) >> 14) & 3u];
                if (ep) {
                    std::memcpy(ep + (d0 & 0x3FFFu), ram_ptr_ + s0, cx);
                    done = true;
                }
            }
            if (done) {
                cpu.set_si(static_cast<uint16_t>(df ? (si - cx) : (si + cx)));
                cpu.set_di(static_cast<uint16_t>(df ? (di - cx) : (di + cx)));
                cpu.set_cx(0);
                return;
            }
        }
    }
    const int step = df ? -1 : 1;
    uint16_t c_si = si, c_di = di, rem = cx;
    while (rem--) {
        mem_w8(cpu.es, c_di, mem_r8(src_seg, c_si));
        c_si = static_cast<uint16_t>(c_si + step);
        c_di = static_cast<uint16_t>(c_di + step);
    }
    cpu.set_si(c_si);
    cpu.set_di(c_di);
    cpu.set_cx(0);
}

void Machine::rep_movsw(uint16_t src_seg) {
    const uint16_t cx = cpu.cx();
    if (cx == 0) return;
    const bool df = cpu.df;
    const uint16_t si = cpu.si();
    const uint16_t di = cpu.di();
    const uint32_t bytes = static_cast<uint32_t>(cx) * 2u;
    if (!df && bytes <= 0x10000u &&
        static_cast<uint32_t>(si) + bytes <= 0x10000u &&
        static_cast<uint32_t>(di) + bytes <= 0x10000u) {
        const uint32_t s0 = (static_cast<uint32_t>(src_seg) << 4) + si;
        const uint32_t d0 = (static_cast<uint32_t>(cpu.es) << 4) + di;
        const uint32_t s1 = s0 + bytes;
        const uint32_t d1 = d0 + bytes;
        if (s1 <= 0x100000u && d1 <= 0x100000u) {
            bool done = false;
            if (s1 <= 0xA0000u && d1 <= 0xA0000u) {
                if (d0 <= s0 || d0 >= s1) {
                    std::memmove(ram_ptr_ + d0, ram_ptr_ + s0, bytes);
                    done = true;
                }
            } else if (s1 <= 0xA0000u && d0 >= 0xA0000u && d1 <= 0xB0000u) {
                done = vga.fast_copy_ram_to_vram(ram_ptr_ + s0, static_cast<uint16_t>(d0 - 0xA0000u),
                                                 static_cast<uint16_t>(bytes), false);
            } else if (s0 >= 0xD0000u && s1 <= 0xE0000u && ((s0 & 0x3FFFu) + bytes <= 0x4000u)) {
                const uint8_t* ep = ems_slot_ptrs_[((s0 - 0xD0000u) >> 14) & 3u];
                if (ep) {
                    const uint8_t* sp = ep + (s0 & 0x3FFFu);
                    if (d1 <= 0xA0000u) {
                        std::memcpy(ram_ptr_ + d0, sp, bytes);
                        done = true;
                    } else if (d0 >= 0xA0000u && d1 <= 0xB0000u) {
                        done = vga.fast_copy_ram_to_vram(sp, static_cast<uint16_t>(d0 - 0xA0000u),
                                                         static_cast<uint16_t>(bytes), false);
                    }
                }
            } else if (s1 <= 0xA0000u && d0 >= 0xD0000u && d1 <= 0xE0000u && ((d0 & 0x3FFFu) + bytes <= 0x4000u)) {
                uint8_t* ep = ems_slot_ptrs_[((d0 - 0xD0000u) >> 14) & 3u];
                if (ep) {
                    std::memcpy(ep + (d0 & 0x3FFFu), ram_ptr_ + s0, bytes);
                    done = true;
                }
            }
            if (done) {
                cpu.set_si(static_cast<uint16_t>(si + bytes));
                cpu.set_di(static_cast<uint16_t>(di + bytes));
                cpu.set_cx(0);
                return;
            }
        }
    }
    const int step = df ? -2 : 2;
    uint16_t c_si = si, c_di = di, rem = cx;
    while (rem--) {
        mem_w16(cpu.es, c_di, mem_r16(src_seg, c_si));
        c_si = static_cast<uint16_t>(c_si + step);
        c_di = static_cast<uint16_t>(c_di + step);
    }
    cpu.set_si(c_si);
    cpu.set_di(c_di);
    cpu.set_cx(0);
}

void Machine::rep_stosb() {
    const uint16_t cx = cpu.cx();
    if (cx == 0) return;
    const bool df = cpu.df;
    const uint16_t di = cpu.di();
    const uint8_t al = cpu.al();
    const bool no_off_wrap = !df
        ? (static_cast<uint32_t>(di) + cx <= 0x10000u)
        : (static_cast<uint32_t>(di) + 1u >= cx);
    if (no_off_wrap) {
        const uint32_t d_lin = (static_cast<uint32_t>(cpu.es) << 4) + di;
        const uint32_t d0 = df ? (d_lin + 1u - cx) : d_lin;
        const uint32_t d1 = d0 + cx;
        if (d1 <= 0xA0000u) {
            std::memset(ram_ptr_ + d0, al, cx);
            cpu.set_di(static_cast<uint16_t>(df ? (di - cx) : (di + cx)));
            cpu.set_cx(0);
            return;
        }
        if (d0 >= 0xA0000u && d1 <= 0xB0000u &&
            vga.fast_fill_vram8(static_cast<uint16_t>(d_lin - 0xA0000u), al, cx, df)) {
            cpu.set_di(static_cast<uint16_t>(df ? (di - cx) : (di + cx)));
            cpu.set_cx(0);
            return;
        }
    }
    const int step = df ? -1 : 1;
    uint16_t c_di = di, rem = cx;
    while (rem--) {
        mem_w8(cpu.es, c_di, al);
        c_di = static_cast<uint16_t>(c_di + step);
    }
    cpu.set_di(c_di);
    cpu.set_cx(0);
}

void Machine::rep_stosw() {
    const uint16_t cx = cpu.cx();
    if (cx == 0) return;
    const bool df = cpu.df;
    const uint16_t di = cpu.di();
    const uint16_t ax = cpu.ax();
    const uint8_t lo = static_cast<uint8_t>(ax & 0xFFu);
    const uint8_t hi = static_cast<uint8_t>(ax >> 8);
    const uint32_t bytes = static_cast<uint32_t>(cx) * 2u;
    if (!df && lo == hi && bytes <= 0x10000u && static_cast<uint32_t>(di) + bytes <= 0x10000u) {
        const uint32_t d0 = (static_cast<uint32_t>(cpu.es) << 4) + di;
        const uint32_t d1 = d0 + bytes;
        if (d1 <= 0xA0000u) {
            std::memset(ram_ptr_ + d0, lo, bytes);
            cpu.set_di(static_cast<uint16_t>(di + bytes));
            cpu.set_cx(0);
            return;
        }
        if (d0 >= 0xA0000u && d1 <= 0xB0000u &&
            vga.fast_fill_vram8(static_cast<uint16_t>(d0 - 0xA0000u), lo, static_cast<uint16_t>(bytes), false)) {
            cpu.set_di(static_cast<uint16_t>(di + bytes));
            cpu.set_cx(0);
            return;
        }
    }
    const int step = df ? -2 : 2;
    uint16_t c_di = di, rem = cx;
    while (rem--) {
        mem_w16(cpu.es, c_di, ax);
        c_di = static_cast<uint16_t>(c_di + step);
    }
    cpu.set_di(c_di);
    cpu.set_cx(0);
}

// --- Clean-room native fast-paths for ORFIELD's EMS tag mapper & Overworld FMAPxx loader ---
bool Machine::try_orfield_fast_ems_map_all() {
    const uint16_t tag = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 4u));
    const uint16_t count = mem_r16(cpu.ds, 0xA0E0u);
    const uint16_t handle = mem_r16(cpu.ds, 0xA0D6u);
    if (handle == 0 || handle >= kMaxEmsHandles || !ems_handles_[handle].in_use) return false;
    const uint16_t tbl_off = mem_r16(cpu.ds, 0xA0DAu);
    const uint16_t tbl_seg = mem_r16(cpu.ds, 0xA0DCu);
    const uint32_t tbl_lin = ((static_cast<uint32_t>(tbl_seg) << 4) + tbl_off) & 0xFFFFFu;
    if (tbl_lin + static_cast<uint32_t>(count) * 2u > 0xA0000u) return false;

    const auto& pages = ems_handles_[handle].physical_pages;
    bool mapped_any = false;
    uint16_t slot = 0;
    for (uint16_t si = 0; si < count; ++si) {
        if (r16(&ram_ptr_[tbl_lin + static_cast<uint32_t>(si) * 2u]) == tag) {
            mem_w16(cpu.ds, 0x0017u, handle);
            const uint16_t cache_ea = static_cast<uint16_t>((slot << 1) + 0x0019u);
            if (mem_r16(cpu.ds, cache_ea) != si) {
                mem_w16(cpu.ds, cache_ea, si);
                if (si < pages.size()) {
                    ems_window_[slot & 3u] = pages[si];
                    mapped_any = true;
                }
            }
            ++slot;
        }
    }
    if (mapped_any) {
        refresh_ems_ptrs();
        ++io_activity_seq_;
    }
    cpu.set_ax(0);
    const uint16_t rip = pop16();
    const uint16_t rcs = pop16();
    cpu.cs = rcs;
    cpu.ip = rip;
    return true;
}

bool Machine::try_orfield_fast_ems_map_one() {
    const uint16_t tag = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 4u));
    const uint16_t nth = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 6u));
    const uint16_t slot = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 8u));
    const uint16_t count = mem_r16(cpu.ds, 0xA0E0u);
    const uint16_t handle = mem_r16(cpu.ds, 0xA0D6u);
    if (handle == 0 || handle >= kMaxEmsHandles || !ems_handles_[handle].in_use) return false;
    const uint16_t tbl_off = mem_r16(cpu.ds, 0xA0DAu);
    const uint16_t tbl_seg = mem_r16(cpu.ds, 0xA0DCu);
    const uint32_t tbl_lin = ((static_cast<uint32_t>(tbl_seg) << 4) + tbl_off) & 0xFFFFFu;
    if (tbl_lin + static_cast<uint32_t>(count) * 2u > 0xA0000u) return false;

    uint16_t rem = static_cast<uint16_t>(nth + 1u);
    uint16_t si = 0;
    for (; si < count; ++si) {
        if (r16(&ram_ptr_[tbl_lin + static_cast<uint32_t>(si) * 2u]) == tag) {
            if (--rem == 0) break;
        }
    }
    mem_w16(cpu.ds, 0x0017u, handle);
    const uint16_t cache_ea = static_cast<uint16_t>((slot << 1) + 0x0019u);
    if (mem_r16(cpu.ds, cache_ea) != si) {
        mem_w16(cpu.ds, cache_ea, si);
        const auto& pages = ems_handles_[handle].physical_pages;
        if (si < pages.size()) {
            ems_window_[slot & 3u] = pages[si];
            refresh_ems_ptrs();
            ++io_activity_seq_;
        }
    }
    cpu.set_ax(0);
    const uint16_t rip = pop16();
    const uint16_t rcs = pop16();
    cpu.cs = rcs;
    cpu.ip = rip;
    return true;
}

bool Machine::try_orfield_fast_load_fmap() {
    const uint16_t region_id = mem_r16(cpu.ss, static_cast<uint16_t>(cpu.sp() + 4u));
    if (region_id >= 100u) return false;
    DataDirCache& dc = dir_cache(this);
    if (!dc.or_dat_ready.load(std::memory_order_acquire)) return false;

    char n_map[16], n_mon[16], n_btm[16];
    std::snprintf(n_map, sizeof(n_map), "FMAP%02u.MAP", static_cast<unsigned>(region_id));
    std::snprintf(n_mon, sizeof(n_mon), "FMAP%02u.MON", static_cast<unsigned>(region_id));
    std::snprintf(n_btm, sizeof(n_btm), "FMAP%02u.BTM", static_cast<unsigned>(region_id));
    // Fall back cleanly if any loose override file exists on disk
    if (dc.scanned && (dc.files.count(n_map) || dc.files.count(n_mon) || dc.files.count(n_btm))) {
        return false;
    }
    auto it_map = or_index_.find(n_map);
    auto it_mon = or_index_.find(n_mon);
    auto it_btm = or_index_.find(n_btm);
    if (it_map == or_index_.end() || it_mon == or_index_.end() || it_btm == or_index_.end()) {
        return false;
    }
    const size_t total_sz = dc.or_dat_mem.size();
    const uint32_t off_map = it_map->second.first, sz_map = it_map->second.second;
    const uint32_t off_mon = it_mon->second.first, sz_mon = it_mon->second.second;
    const uint32_t off_btm = it_btm->second.first, sz_btm = it_btm->second.second;
    if (off_map + sz_map > total_sz || off_mon + sz_mon > total_sz || off_btm + sz_btm > total_sz) {
        return false;
    }
    if (sz_map < 48u || sz_mon < 48u || sz_btm < 48u) return false;

    const uint8_t* p_map = dc.or_dat_mem.data() + off_map;
    const uint8_t* p_mon = dc.or_dat_mem.data() + off_mon;
    const uint8_t* p_btm = dc.or_dat_mem.data() + off_btm;
    const uint16_t w = r16(p_map + 6);
    const uint16_t h = r16(p_map + 8);
    const uint32_t cells = static_cast<uint32_t>(w) * static_cast<uint32_t>(h);
    if (cells == 0 || 48u + cells * 2u > sz_map || 48u + cells > sz_mon || 48u + cells > sz_btm) {
        return false;
    }

    const uint16_t map_seg = mem_r16(cpu.ds, 0x003Eu);
    const uint32_t map_lin = static_cast<uint32_t>(map_seg) << 4;
    if (map_lin + cells * 2u > 0xA0000u) return false;

    const uint16_t handle = mem_r16(cpu.ds, 0xA0D6u);
    const uint16_t count = mem_r16(cpu.ds, 0xA0E0u);
    if (handle == 0 || handle >= kMaxEmsHandles || !ems_handles_[handle].in_use) return false;
    const uint16_t tbl_off = mem_r16(cpu.ds, 0xA0DAu);
    const uint16_t tbl_seg = mem_r16(cpu.ds, 0xA0DCu);
    const uint32_t tbl_lin = ((static_cast<uint32_t>(tbl_seg) << 4) + tbl_off) & 0xFFFFFu;
    if (tbl_lin + static_cast<uint32_t>(count) * 2u > 0xA0000u) return false;

    const uint16_t tag_mon = mem_r16(cpu.ds, 0x0048u);
    const uint16_t tag_btm = mem_r16(cpu.ds, 0x004Au);
    const auto& pages = ems_handles_[handle].physical_pages;
    std::vector<uint16_t> mon_logical, btm_logical;
    mon_logical.reserve(4);
    btm_logical.reserve(4);
    for (uint16_t si = 0; si < count; ++si) {
        const uint16_t t = r16(&ram_ptr_[tbl_lin + static_cast<uint32_t>(si) * 2u]);
        if (t == tag_mon && si < pages.size()) mon_logical.push_back(si);
        if (t == tag_btm && si < pages.size()) btm_logical.push_back(si);
    }
    const uint32_t need_pages = (cells + 0x3FFFu) >> 14;
    if (mon_logical.size() < need_pages || btm_logical.size() < need_pages) return false;

    // 1. Copy FMAPxx.MAP into conventional RAM & update dimensions
    mem_w16(cpu.ds, 0x9F1Cu, w);
    mem_w16(cpu.ds, 0x9F1Au, h);
    std::memcpy(&ram_ptr_[map_lin], p_map + 48, cells * 2u);

    // 2. Copy FMAPxx.MON (+48) directly into EMS pages of tag ds:0x0048
    auto copy_into_ems_tag = [&](const uint8_t* src, const std::vector<uint16_t>& lpages, uint32_t len) {
        uint32_t done = 0;
        for (size_t idx = 0; done < len && idx < lpages.size(); ++idx) {
            const uint32_t chunk = std::min<uint32_t>(len - done, 0x4000u);
            const int phys = pages[lpages[idx]];
            std::memcpy(ems_storage_.data() + static_cast<size_t>(phys) * 16384u, src + done, chunk);
            done += chunk;
        }
    };
    copy_into_ems_tag(p_mon + 48, mon_logical, cells);
    // 3. Copy FMAPxx.BTM (+48) directly into EMS pages of tag ds:0x004a
    copy_into_ems_tag(p_btm + 48, btm_logical, cells);

    // Leave tag_btm mapped into EMS window (matching final state of original 1f05:0282)
    mem_w16(cpu.ds, 0x0017u, handle);
    for (size_t slot = 0; slot < btm_logical.size() && slot < 4u; ++slot) {
        const uint16_t si = btm_logical[slot];
        mem_w16(cpu.ds, static_cast<uint16_t>((slot << 1) + 0x0019u), si);
        ems_window_[slot] = pages[si];
    }
    refresh_ems_ptrs();
    ++io_activity_seq_;

    const uint16_t rip = pop16();
    const uint16_t rcs = pop16();
    cpu.cs = rcs;
    cpu.ip = rip;
    return true;
}

} // namespace orfd::recomp
