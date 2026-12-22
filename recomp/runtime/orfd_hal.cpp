#include "orfd_hal.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <sstream>
#ifdef __vita__
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#else
#include <dirent.h>
#include <thread>
#endif

namespace orfd::recomp {

extern uint32_t g_orfd_vga_write_seq;

namespace {
struct QuitModuleSignal {};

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

void stop_or_dat_preload(DataDirCache& dc) {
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
#else
    if (dc.preload_thread.joinable()) {
        dc.preload_thread.join();
    }
    dc.or_dat_ready.store(false, std::memory_order_release);
    dc.or_dat_mem.clear();
    dc.preload_abort.store(false, std::memory_order_release);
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
} // namespace

Machine::Machine() : ram(0x110000, 0), ems_storage_(static_cast<size_t>(kMaxEmsPages) * 16384u, 0) {
    ram_ptr_ = ram.data();
    dos_files_.fill(nullptr);
    ems_page_used_.fill(false);
    refresh_ems_ptrs();
}

Machine::~Machine() {
    auto it = dir_cache_map().find(this);
    if (it != dir_cache_map().end()) {
        stop_or_dat_preload(it->second);
    }
    for (auto& f : dos_files_) {
        if (f) { std::fclose(f); f = nullptr; }
    }
    dir_cache_map().erase(this);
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
    const int font_handle = ems_alloc_pages(std::max(26, font_pages));
    if (font_handle < 0) return false;
    for (int p = 0; p < font_pages; ++p) {
        const size_t src_off = static_cast<size_t>(p) * 16384;
        const size_t n = std::min<size_t>(16384, font_data.size() - src_off);
        std::memcpy(ems_handle_page_ptr(font_handle, p), font_data.data() + src_off, n);
    }
    w16(&ram[0x03FC], static_cast<uint16_t>(font_handle));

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

    return true;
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

    if (!desc.is_clean_room) {
        if (!load_mz_image(desc.dat_filename)) return -1;
    }
    // Reset VGA VBlank & pacing state machine on module entry
    vb_in_retrace_ = false;
    vb_saw_active_ = false;
    pace_last_present_us_ = 0;
    pace_last_vga_seq_ = g_orfd_vga_write_seq;
    pace_last_io_seq_ = io_activity_seq_;
    pace_idle_yields_ = 0;
    pace_pending_present_ = false;
    pace_pending_since_us_ = 0;
    last_tick_us_ = 0;
    clear_input_queue();

    log_msg(std::string("Entering module ") + desc.name + (desc.is_clean_room ? " [CLEAN-ROOM]" : " [LIFTED]"));
    try {
        desc.entry(*this);
    } catch (const QuitModuleSignal&) {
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
    set_next_module_id(static_cast<uint16_t>(initial_module_id));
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
        // APPARE.EXE 0x5d9..0x5ef: OPENING (8) and ENDING (9) return to ORTITLE (6)
        if (mod == 8 || mod == 9) {
            set_next_module_id(6);
        }
        if (deterministic_mode && max_virtual_ticks > 0 && virtual_tick_count >= max_virtual_ticks) {
            break;
        }
    }
    audio.stop_cd_track();
    audio.stop_sfx();
    return 0;
}

// 0 = Normal DOS speed (hold L for 60Hz dash), 1 = Native 2x walk speed (20-30Hz), 2 = Always 60Hz turbo walk
int g_orfd_walk_speed_mode = 0;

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
    if (quit_requested && !in_timer_cb_) {
        cpu.halt_module = true;
        if (active_module != nullptr) {
            throw QuitModuleSignal{};
        }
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
        fire_60hz_tick();
        if (max_virtual_ticks > 0 && virtual_tick_count >= max_virtual_ticks) {
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) {
                throw QuitModuleSignal{};
            }
        }
        return;
    }

    const uint64_t now = host.now_us ? host.now_us() : 0;
    constexpr uint64_t kFrameUs = 16667; // 60 Hz
    if (last_tick_us_ == 0) {
        fire_60hz_tick();
        return;
    }

    if (force_tick) {
        // Explicit 0x3DA VSync wait: if a deferred present is waiting, flush it cleanly;
        // otherwise advance one 60Hz tick and present the completed frame.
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
        fire_60hz_tick();
        return;
    }

    // Cooperative background yield (timer-wait loops like while (ds:0x0028 < N), idle loops, loading)
    const uint32_t cur_vga_seq = g_orfd_vga_write_seq;
    const uint32_t cur_io_seq = io_activity_seq_;
    const bool vga_active = (cur_vga_seq != pace_last_vga_seq_);
    const bool io_active = (cur_io_seq != pace_last_io_seq_);
    pace_last_vga_seq_ = cur_vga_seq;
    pace_last_io_seq_ = cur_io_seq;

    // Distinguish true tight timer-wait spin loops (e.g. while (ds:0x0028 < 4), where registers
    // never change across yields) from active CPU/RAM/EMS computation (e.g. FMAPxx region copy
    // or LZSS decompression) so we NEVER inject a false 15ms sleep mid-region-load!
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

    if (vga_active || io_active) {
        pace_idle_yields_ = 0;
    } else {
        ++pace_idle_yields_;
    }

    if (pace_pending_present_) {
        // INT F1h already ticked & woke any ds:0x0028 loop. Defer present_frame() just long enough
        // for an immediate flip_page (0x1897) to switch display_start_ onto THIS exact VSync slot
        // (eliminates the 4-5-4-5 overworld limp & 4-5-6 town judder!).
        // If still spinning idle (no VRAM/IO writes for 2 yield checks, <0.2ms) or >12ms elapsed,
        // flush present_frame() now so the platform sleeps cleanly to the next 60.0 Hz VSync.
        if ((!vga_active && !io_active && pace_idle_yields_ >= 2u) ||
            now >= pace_pending_since_us_ + 12000u) {
            flush_present();
        }
        return;
    }

    if (host.sleep_us == nullptr) {
        // Display-paced platform (PS Vita / Vita3K / --profile): present_frame() owns the 60 Hz
        // VSync deadline.
        // - True tight wait loop (same_regs && !vga_active && !io_active): sleep cleanly at 1.0ms!
        // - Active non-VGA compute (map copy / LZSS, registers changing): run uninterrupted up to
        //   10ms so Overworld region loads finish inside ONE single 16.7ms frame without a fake sleep!
        const uint64_t idle_threshold = same_regs ? 1000u : 10000u;
        if (!vga_active && !io_active && pace_idle_yields_ >= 2u &&
            now >= pace_last_present_us_ + idle_threshold) {
            run_60hz_timer_and_input();
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
            return;
        }
        // Active CPU/IO/blitter work (map loading, LZSS, multi-tile redraw): run at full speed,
        // tighten cap to 20ms (VGA active) / 16.7ms so heavy Overworld redraws never drop extra frames.
        const uint64_t active_cap = vga_active ? 20000u : 16667u;
        if (now >= pace_last_present_us_ + active_cap) {
            fire_60hz_tick();
        }
    } else {
        if (now >= pace_last_present_us_ + kFrameUs) {
            if (vga_active && now < pace_last_present_us_ + 28000u) return;
            run_60hz_timer_and_input();
            if (cpu.halt_module) return;
            pace_pending_present_ = true;
            pace_pending_since_us_ = now;
            pace_idle_yields_ = 0;
            vb_in_retrace_ = true;
            vb_saw_active_ = false;
        }
    }
}

void Machine::run_60hz_timer_and_input() {
    ++virtual_tick_count;
    if (host.poll_input) {
        uint16_t held = 0;
        bool quit = false;
        host.poll_input(held, quit);
        update_input_keys(held);
        if (quit) {
            quit_requested = true;
            cpu.halt_module = true;
            if (active_module != nullptr) {
                throw QuitModuleSignal{};
            }
            return;
        }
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

void Machine::fire_60hz_tick() {
    run_60hz_timer_and_input();
    if (cpu.halt_module) return;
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
    if (phys < 0) return 0;
    return ems_storage_[static_cast<size_t>(phys) * 16384u + (frame_off & 0x3FFFu)];
}

void Machine::ems_write8(uint16_t frame_off, uint8_t val) {
    const int slot = (frame_off >> 14) & 3;
    const int phys = ems_window_[slot];
    if (phys < 0) return;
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
