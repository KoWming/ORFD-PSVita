#include "orfd_hal.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace orfd::recomp {
// Lifted module descriptors (linked from .work-data/recomp/gen/)
namespace mod_opening { ModuleDescriptor descriptor(); }
namespace mod_ortitle { ModuleDescriptor descriptor(); }
namespace mod_ending  { ModuleDescriptor descriptor(); }
namespace mod_orfield { ModuleDescriptor descriptor(); }
namespace mod_orbtl   { ModuleDescriptor descriptor(); }
namespace mod_sfight  { ModuleDescriptor descriptor(); }
namespace mod_nekorun { ModuleDescriptor descriptor(); }
namespace clean_title   { ModuleDescriptor descriptor(); }
namespace clean_opening { ModuleDescriptor descriptor(); }
namespace clean_ending  { ModuleDescriptor descriptor(); }
} // namespace orfd::recomp

namespace {

bool write_ppm(const std::string& path, const orfd::recomp::VgaDevice& vga) {
    std::vector<uint8_t> idx(640u * 400u);
    uint32_t pal[256]{};
    vga.render_indexed(idx.data(), 640);
    vga.fill_palette_abgr(pal);

    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n640 400\n255\n");
    std::vector<uint8_t> rgb(640u * 400u * 3u);
    for (size_t i = 0; i < idx.size(); ++i) {
        const uint32_t c = pal[idx[i]];
        rgb[i * 3 + 0] = static_cast<uint8_t>(c & 0xFFu);
        rgb[i * 3 + 1] = static_cast<uint8_t>((c >> 8) & 0xFFu);
        rgb[i * 3 + 2] = static_cast<uint8_t>((c >> 16) & 0xFFu);
    }
    const bool ok = std::fwrite(rgb.data(), 1, rgb.size(), f) == rgb.size();
    std::fclose(f);
    return ok;
}

uint64_t frame_hash(const orfd::recomp::VgaDevice& vga) {
    std::vector<uint8_t> idx(640u * 400u);
    uint32_t pal[256]{};
    vga.render_indexed(idx.data(), 640);
    vga.fill_palette_abgr(pal);
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : idx) { h ^= b; h *= 1099511628211ull; }
    for (int i = 0; i < 16; ++i) { h ^= pal[i]; h *= 1099511628211ull; }
    return h;
}

int parse_module_id(const std::string& s) {
    if (s == "field" || s == "orfield") return 0;
    if (s == "battle" || s == "orbtl") return 1;
    if (s == "sfight") return 2;
    if (s == "nekorun") return 3;
    if (s == "title" || s == "ortitle") return 6;
    if (s == "opening") return 8;
    if (s == "ending") return 9;
    return std::atoi(s.c_str());
}

struct KeyEvent {
    uint64_t start_tick = 0;
    uint64_t end_tick = 0;
    uint16_t mask = 0;
};

uint16_t parse_key_name(const std::string& k) {
    using namespace orfd::recomp;
    if (k == "up") return kKeyUp;
    if (k == "down") return kKeyDown;
    if (k == "left") return kKeyLeft;
    if (k == "right") return kKeyRight;
    if (k == "z") return kKeyZ;
    if (k == "x") return kKeyX;
    if (k == "esc") return kKeyEsc;
    if (k == "space") return kKeySpace;
    if (k == "shift") return kKeyLShift;
    if (k == "enter") return kKeyEnter;
    return static_cast<uint16_t>(std::strtoul(k.c_str(), nullptr, 0));
}

} // namespace

int main(int argc, char** argv) {
    std::string data_dir = ".work-data/recomp/ref-data";
    std::string save_dir = ".work-data/recomp/saves";
    std::string out_dir  = ".work-data/recomp/frames";
    std::string save_file;
    std::string test_adp_path;
    std::string module_arg = "title";
    bool full_loop = false;
    bool m_trace = false;
    bool use_clean_outer = false;
    bool profile_rt = false;
    uint64_t max_ticks = 300;
    int dump_every = 30;
    std::vector<KeyEvent> script_keys;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--data" && i + 1 < argc) data_dir = argv[++i];
        else if (a == "--save-dir" && i + 1 < argc) save_dir = argv[++i];
        else if (a == "--save" && i + 1 < argc) save_file = argv[++i];
        else if (a == "--test-adp" && i + 1 < argc) test_adp_path = argv[++i];
        else if (a == "--out" && i + 1 < argc) out_dir = argv[++i];
        else if (a == "--module" && i + 1 < argc) module_arg = argv[++i];
        else if (a == "--loop") full_loop = true;
        else if (a == "--trace") m_trace = true;
        else if (a == "--clean-outer") use_clean_outer = true;
        else if (a == "--profile") profile_rt = true;
        else if (a == "--ticks" && i + 1 < argc) max_ticks = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--dump-every" && i + 1 < argc) dump_every = std::atoi(argv[++i]);
        else if (a == "--key" && i + 1 < argc) {
            // Format: start-end:keyname  (e.g. 60-65:down  or  120-125:enter)
            std::string spec = argv[++i];
            auto colon = spec.find(':');
            auto dash = spec.find('-');
            if (colon != std::string::npos && dash != std::string::npos && dash < colon) {
                KeyEvent ev;
                ev.start_tick = std::strtoull(spec.substr(0, dash).c_str(), nullptr, 10);
                ev.end_tick   = std::strtoull(spec.substr(dash + 1, colon - dash - 1).c_str(), nullptr, 10);
                ev.mask       = parse_key_name(spec.substr(colon + 1));
                script_keys.push_back(ev);
            }
        }
    }

    orfd::recomp::Machine m;
    m.deterministic_mode = !profile_rt;
    m.trace_io = m_trace;
    m.max_virtual_ticks = max_ticks;
    m.yield_interval = profile_rt ? 4096 : 2048;

    const auto t0_steady = std::chrono::steady_clock::now();
    auto now_us_fn = [&]() -> uint64_t {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - t0_steady).count());
    };
    if (profile_rt) {
        m.host.now_us = now_us_fn;
        m.host.sleep_us = nullptr; // Match PS Vita: present_frame owns 60 Hz VSync pacing
    }

    std::vector<uint32_t> scanout_buf(profile_rt ? 640u * 400u : 0u);
    std::vector<double> frame_dt_ms;
    std::vector<double> cpu_work_ms;
    std::vector<double> flip_dt_ms;
    std::vector<uint64_t> flip_tick_deltas;
    uint64_t prev_present_us = 0;
    uint64_t next_deadline_us = 0;
    uint64_t prev_flip_count = 0;
    uint64_t prev_flip_us = 0;
    uint64_t prev_flip_tick = 0;
    uint16_t prev_disp_start = 0xFFFFu;
    uint64_t prev_scroll_seq = 0;
    uint64_t scroll_ev_count = 0;
    int16_t last_sc_dx = 0, last_sc_dy = 0;
    uint64_t scan_full = 0, scan_partial = 0, scan_skipped = 0;
    uint64_t last_hash = 0;
    int dumped_count = 0;
    int last_track = -1;

    struct ProfileStop {};
    m.host.poll_input = [&](uint16_t& held, bool& quit) {
        held = 0;
        for (const auto& ev : script_keys) {
            if (m.virtual_tick_count >= ev.start_tick && m.virtual_tick_count <= ev.end_tick) {
                held |= ev.mask;
            }
        }
        quit = (max_ticks > 0 && m.virtual_tick_count >= max_ticks);
        if (profile_rt && quit) throw ProfileStop{};
    };
    m.host.get_rtc = [](uint8_t& h, uint8_t& min, uint8_t& s, uint8_t& cs) {
        h = 12; min = 0; s = 0; cs = 0;
        return true;
    };
    m.host.present_frame = [&](const orfd::recomp::VgaDevice& vga, uint64_t tick) {
        if (profile_rt) {
            const uint16_t ds = vga.display_start();
            const bool full_redraw = (prev_disp_start == 0xFFFFu) || vga.palette_dirty() || ds != prev_disp_start;
            if (full_redraw) {
                orfd::recomp::render_vga_abgr32(vga, scanout_buf.data(), 640, nullptr);
                prev_disp_start = ds;
                ++scan_full;
            } else if (vga.any_dirty_row()) {
                orfd::recomp::render_vga_abgr32(vga, scanout_buf.data(), 640, vga.dirty_rows_mask());
                ++scan_partial;
            } else {
                ++scan_skipped;
            }
            const auto sc = vga.last_scroll();
            if (sc.flip_seq != prev_scroll_seq) {
                prev_scroll_seq = sc.flip_seq;
                if (sc.dx != 0 || sc.dy != 0) {
                    ++scroll_ev_count;
                    last_sc_dx = sc.dx;
                    last_sc_dy = sc.dy;
                }
            }
            const uint64_t after_render_us = now_us_fn();
            if (prev_present_us != 0) {
                cpu_work_ms.push_back(static_cast<double>(after_render_us - prev_present_us) / 1000.0);
            }
            constexpr uint64_t kFrameUs = 16667u;
            if (next_deadline_us == 0 || after_render_us > next_deadline_us + kFrameUs * 2u) {
                next_deadline_us = after_render_us + kFrameUs;
            } else {
                if (after_render_us < next_deadline_us) {
                    std::this_thread::sleep_until(t0_steady + std::chrono::microseconds(next_deadline_us));
                }
                next_deadline_us += kFrameUs;
            }
            const uint64_t done_us = now_us_fn();
            if (prev_present_us != 0) {
                const double dt = static_cast<double>(done_us - prev_present_us) / 1000.0;
                if (dt > 50.0) {
                    std::printf("[SLOW tick %llu] dt=%.1fms cs:ip=%04x:%04x flips=%llu\n",
                                static_cast<unsigned long long>(tick), dt,
                                static_cast<unsigned>(m.cpu.cs), static_cast<unsigned>(m.cpu.ip),
                                static_cast<unsigned long long>(vga.flip_count()));
                }
                frame_dt_ms.push_back(dt);
            }
            prev_present_us = done_us;
            const uint64_t fc = vga.flip_count();
            if (fc != prev_flip_count) {
                if (prev_flip_us != 0) {
                    flip_dt_ms.push_back(static_cast<double>(done_us - prev_flip_us) / 1000.0);
                    flip_tick_deltas.push_back(tick - prev_flip_tick);
                }
                prev_flip_count = fc;
                prev_flip_us = done_us;
                prev_flip_tick = tick;
            }
        }
        const int trk = m.audio.current_track();
        if (trk != last_track) {
            last_track = trk;
            std::printf("[tick %4llu] BGM track -> %d\n", static_cast<unsigned long long>(tick), trk);
        }
        if (m_trace && (tick % 100) == 0) {
            std::printf("[trace tick %5llu] cs:ip=%04x:%04x sp=%04x next_mod=%u flips=%llu\n",
                        static_cast<unsigned long long>(tick),
                        static_cast<unsigned>(m.cpu.cs), static_cast<unsigned>(m.cpu.ip),
                        static_cast<unsigned>(m.cpu.sp()),
                        static_cast<unsigned>(m.next_module_id()),
                        static_cast<unsigned long long>(vga.flip_count()));
        }
        if (dump_every > 0 && (tick == 1 || (tick % static_cast<uint64_t>(dump_every)) == 0 || tick == max_ticks)) {
            const uint64_t h = frame_hash(vga);
            if (h != last_hash || tick == max_ticks) {
                last_hash = h;
                char fname[512];
                std::snprintf(fname, sizeof(fname), "%s/%s_t%05llu.ppm",
                              out_dir.c_str(), module_arg.c_str(),
                              static_cast<unsigned long long>(tick));
                if (write_ppm(fname, vga)) {
                    ++dumped_count;
                    std::printf("[tick %4llu] Dumped %s (hash=%016llx flips=%llu sfx=%llu)\n",
                                static_cast<unsigned long long>(tick), fname,
                                static_cast<unsigned long long>(h),
                                static_cast<unsigned long long>(vga.flip_count()),
                                static_cast<unsigned long long>(m.audio.sfx_trigger_count()));
                }
            }
        }
    };

    if (!m.init_environment(data_dir, save_dir)) {
        std::fprintf(stderr, "Failed to initialize ORFD environment in %s\n", data_dir.c_str());
        return 1;
    }

    if (!test_adp_path.empty()) {
        if (!m.audio.open_adp_pack(test_adp_path)) {
            std::fprintf(stderr, "ADP test FAILED: could not open %s\n", test_adp_path.c_str());
            return 1;
        }
        int tracks[] = {2, 13, 22};
        std::vector<int16_t> buf(44100 * 2);
        for (int trk : tracks) {
            m.audio.play_cd_track(trk);
            m.audio.mix_stereo_44100(buf.data(), 44100);
            int32_t peak = 0;
            uint64_t energy = 0;
            for (int16_t s : buf) {
                int32_t a = s < 0 ? -int32_t(s) : int32_t(s);
                if (a > peak) peak = a;
                energy += static_cast<uint64_t>(a);
            }
            std::printf("ADP track %2d: 1.0s decoded @ 44100Hz stereo | peak=%d mean_abs=%llu first_sample=%d\n",
                        trk, peak, static_cast<unsigned long long>(energy / buf.size()), static_cast<int>(buf[0]));
            if (peak < 500) {
                std::fprintf(stderr, "ADP test FAILED: track %d appears silent!\n", trk);
                return 1;
            }
        }
        // Verify atomic BGM volume scaling (after 10ms anti-click tail fade-out, 0% must be exact silence!)
        m.audio.set_bgm_volume(0);
        m.audio.play_cd_track(2);
        m.audio.mix_stereo_44100(buf.data(), 4096);
        int32_t mute_peak = 0;
        for (int i = 512 * 2; i < 4096 * 2; ++i) mute_peak = std::max(mute_peak, std::abs(int32_t(buf[i])));
        m.audio.set_bgm_volume(100);
        if (mute_peak != 0) {
            std::fprintf(stderr, "ADP test FAILED: bgm_volume=0 produced peak=%d after 10ms fade-out\n", mute_peak);
            return 1;
        }
        std::printf("ADP audio + anti-click fade + volume control verification PASS!\n");
        return 0;
    }

    if (!save_file.empty()) {
        std::FILE* sf = std::fopen(save_file.c_str(), "rb");
        if (!sf) {
            std::fprintf(stderr, "Failed to open save file %s\n", save_file.c_str());
            return 1;
        }
        uint8_t* st = m.shared_state();
        const size_t got = std::fread(st, 1, 0xBE8, sf);
        std::fclose(sf);
        if (got != 0xBE8) {
            std::fprintf(stderr, "Save file %s expected 3048 bytes, got %zu\n", save_file.c_str(), got);
            return 1;
        }
        st[0xBBA + 0x18] = 0u; st[0xBBA + 0x19] = 0u; // slot 0
        st[0xBBA + 0x1A] = 6u; st[0xBBA + 0x1B] = 0u; // prev = ORTITLE
        st[0xBBA + 0x1C] = 0u; st[0xBBA + 0x1D] = 0u; // next = ORFIELD
        std::printf("Loaded DOS save %s into shared_state (0xBE8 bytes)\n", save_file.c_str());
    }

    m.register_module(use_clean_outer ? orfd::recomp::clean_opening::descriptor() : orfd::recomp::mod_opening::descriptor());
    m.register_module(use_clean_outer ? orfd::recomp::clean_title::descriptor()   : orfd::recomp::mod_ortitle::descriptor());
    m.register_module(use_clean_outer ? orfd::recomp::clean_ending::descriptor()  : orfd::recomp::mod_ending::descriptor());
    m.register_module(orfd::recomp::mod_orfield::descriptor());
    m.register_module(orfd::recomp::mod_orbtl::descriptor());
    m.register_module(orfd::recomp::mod_sfight::descriptor());
    m.register_module(orfd::recomp::mod_nekorun::descriptor());

    const int mod_id = parse_module_id(module_arg);
    int rc = 0;
    try {
        rc = full_loop ? m.run_game_loop(mod_id) : m.run_single_module(mod_id);
    } catch (const ProfileStop&) {
        rc = 0;
    }
    std::printf("Finished module=%s rc=%d ticks=%llu next_mod=%u flips=%llu dumped=%d\n",
                module_arg.c_str(), rc,
                static_cast<unsigned long long>(m.virtual_tick_count),
                static_cast<unsigned>(m.next_module_id()),
                static_cast<unsigned long long>(m.vga.flip_count()),
                dumped_count);
    if (profile_rt && !frame_dt_ms.empty()) {
        auto stats = [](std::vector<double> v, const char* label) {
            if (v.empty()) return;
            std::sort(v.begin(), v.end());
            double sum = 0.0;
            for (double x : v) sum += x;
            auto pct = [&](double p) {
                size_t idx = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
                return v[idx];
            };
            std::printf("[PROFILE] %-12s n=%4zu avg=%6.2fms min=%6.2fms p50=%6.2fms p95=%6.2fms p99=%6.2fms max=%6.2fms\n",
                        label, v.size(), sum / static_cast<double>(v.size()),
                        v.front(), pct(0.50), pct(0.95), pct(0.99), v.back());
        };
        stats(frame_dt_ms, "frame_dt");
        stats(cpu_work_ms, "cpu_work");
        stats(flip_dt_ms,  "flip_dt");
        if (!flip_tick_deltas.empty()) {
            std::printf("[PROFILE] flip tick deltas (first 30):");
            size_t st_i = flip_tick_deltas.size() > 35 ? flip_tick_deltas.size() - 35 : 0; for (size_t i = st_i; i < flip_tick_deltas.size(); ++i) {
                std::printf(" %llu", static_cast<unsigned long long>(flip_tick_deltas[i]));
            }
            std::printf("\n");
            std::printf("[PROFILE] flip dt_ms      (first 20):");
            size_t st_d = flip_dt_ms.size() > 25 ? flip_dt_ms.size() - 25 : 0; for (size_t i = st_d; i < flip_dt_ms.size(); ++i) {
                std::printf(" %.1f", flip_dt_ms[i]);
            }
            std::printf("\n");
        }
        std::printf("[PROFILE] scanout: full=%llu partial=%llu skipped=%llu | scroll_events=%llu (last dx=%d dy=%d)\n",
                    static_cast<unsigned long long>(scan_full),
                    static_cast<unsigned long long>(scan_partial),
                    static_cast<unsigned long long>(scan_skipped),
                    static_cast<unsigned long long>(scroll_ev_count),
                    static_cast<int>(last_sc_dx), static_cast<int>(last_sc_dy));
    }
    return rc < 0 ? 1 : 0;
}
