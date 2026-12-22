#pragma once
#include "orfd_audio.hpp"
#include "orfd_cpu.hpp"
#include "orfd_vga.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace orfd::recomp {

// Bit masks matching APPARE.EXE scancode table at 0x0834 -> 0000:03EE / 0000:03F6
enum KeyBits : uint16_t {
    kKeyUp      = 1u << 0,
    kKeyDown    = 1u << 1,
    kKeyLeft    = 1u << 2,
    kKeyRight   = 1u << 3,
    kKeyZ       = 1u << 4,
    kKeyX       = 1u << 5,
    kKeyEsc     = 1u << 6,
    kKeySpace   = 1u << 7,
    kKeyLShift  = 1u << 8,
    kKeyNum0    = 1u << 9,
    kKeyNum1    = 1u << 10,
    kKeyNum3    = 1u << 11,
    kKeyNum5    = 1u << 12,
    kKeyNum7    = 1u << 13,
    kKeyNum9    = 1u << 14,
    kKeyEnter   = 1u << 15,
};

struct HostCallbacks {
    // Poll current held key bitmask; set quit=true to exit cleanly.
    std::function<void(uint16_t& held_keys, bool& quit)> poll_input;
    // Present current 640x400 VGA screen to GPU/display or capture to file.
    std::function<void(const VgaDevice& vga, uint64_t tick_index)> present_frame;
    // Monotonic clock in microseconds (if null, virtual deterministic 60Hz clock is used).
    std::function<uint64_t()> now_us;
    // Optional sleep in microseconds when game is idle-spinning for next tick.
    std::function<void(uint32_t us)> sleep_us;
    // Optional deterministic RTC time override (hour, min, sec, centisec) for tests.
    std::function<bool(uint8_t& h, uint8_t& m, uint8_t& s, uint8_t& cs)> get_rtc;
    // Optional deterministic RTC date override (year, month, day, weekday)
    std::function<bool(uint16_t& year, uint8_t& month, uint8_t& day, uint8_t& weekday)> get_date;
    // Optional diagnostic log hook
    std::function<void(const std::string& msg)> log;
    // Optional notification for instant save-state lifecycle ("saved", "restored", "fallback_title")
    std::function<void(const char* event_tag)> on_state_event;
};

class Machine;

// Module entry function signature (implemented by either lifted native C++ or clean-room C++)
using ModuleEntryFn = void (*)(Machine& m);
using IndirectDispatchFn = bool (*)(Machine& m, uint16_t cs, uint16_t ip);

struct ModuleDescriptor {
    int module_id = -1;       // APPARE ctrl[0x1C] id (0=ORFIELD,1=ORBTL,2=SFIGHT,3=NEKORUN,6=ORTITLE,8=OPENING,9=ENDING)
    const char* name = "";
    const char* dat_filename = "";
    bool is_clean_room = false;
    ModuleEntryFn entry = nullptr;
    IndirectDispatchFn dispatch = nullptr;
};

// Complete clean-room ORFD machine runtime (APPARE.EXE replacement + EMS + DOS + VGA + Audio)
class Machine {
public:
    static constexpr uint16_t kLoadSeg       = 0x1000;
    static constexpr uint16_t kPspSeg        = 0x0FF0;
    static constexpr uint16_t kStateSeg      = 0x0060; // 0060:0000..0BE7 (3048 bytes)
    static constexpr uint16_t kWavTableSeg   = 0x0120; // 0120:0000..018F (400 bytes)
    static constexpr uint16_t kOrIndexSeg    = 0x0140; // 0140:0000..AD63 (~44.4KB)
    static constexpr uint16_t kEmsFrameSeg   = 0xD000; // D000:0000..FFFF (64KB EMS page frame)
    static constexpr uint16_t kHeapTopSeg    = 0x9FFF;
    static constexpr int      kMaxEmsPages   = 256;    // 4 MiB total EMS (256 * 16 KiB)
    static constexpr int      kMaxEmsHandles = 32;

    CpuState cpu;
    VgaDevice vga;
    AudioEngine audio;

    // 1 MiB flat real-mode conventional RAM
    std::vector<uint8_t> ram;

    // Runtime configuration
    std::string data_dir;      // Read-only assets (OR.DAT, *.DAT, ORFD_BGM.ADP or ORFD.cue/bin)
    std::string save_dir;      // Writable saves (APPARE01..08.SAV)
    HostCallbacks host;

    // Cooperative yield / 60Hz timer pacing
    uint32_t yield_budget = 0;
    uint32_t yield_interval = 4096;
    bool deterministic_mode = false;
    bool trace_io = false;
    uint64_t virtual_tick_count = 0;
    uint64_t max_virtual_ticks = 0; // 0 = unlimited
    bool quit_requested = false;

    // Instant Save State / Auto-Resume state (A/B power-loss-safe snapshots)
    bool resume_from_snapshot = false;
    bool instant_save_enabled = true;
    bool return_to_title_requested = false;
    std::string state_dir;

    // Active lifted module dispatch table (set while running a lifted module)
    const ModuleDescriptor* active_module = nullptr;
    uint32_t active_image_end_seg = 0x2000;

    Machine();
    ~Machine();

    // Initialize APPARE.EXE equivalent environment: open OR.DAT, build index at 0000:03FE,
    // preload CFONT.FNT & WAV1..4.DAT into EMS, initialize 3048B shared state at 0000:03F8.
    bool init_environment(const std::string& readonly_data_dir, const std::string& writable_save_dir);

    // Load a DOS MZ executable into RAM at kLoadSeg, apply relocations, setup PSP/CS/IP/SS/SP.
    // (Used when initializing static data & segments before entering a lifted native C++ module.)
    bool load_mz_image(const std::string& dat_filename);

    // Run APPARE.EXE's module dispatch loop (ctrl[0x1C]: 6->ORTITLE, 8->OPENING, 0->ORFIELD, etc.)
    // Uses registered modules (clean-room overrides take priority over lifted modules).
    void register_module(const ModuleDescriptor& desc);
    int run_game_loop(int initial_module_id = 6);
    int run_single_module(int module_id);

    // Flat real-mode memory accessors (automatically route 0xA0000->VGA and 0xD0000->EMS)
    inline uint32_t linear_addr(uint16_t seg, uint16_t off) const {
        return (static_cast<uint32_t>(seg) << 4) + static_cast<uint32_t>(off);
    }

    inline uint8_t ems_read8_fast(uint16_t frame_off) const {
        const uint8_t* p = ems_slot_ptrs_[(frame_off >> 14) & 3u];
        return __builtin_expect(p != nullptr, 1) ? p[frame_off & 0x3FFFu] : 0u;
    }
    inline void ems_write8_fast(uint16_t frame_off, uint8_t val) {
        uint8_t* p = ems_slot_ptrs_[(frame_off >> 14) & 3u];
        if (__builtin_expect(p != nullptr, 1)) p[frame_off & 0x3FFFu] = val;
    }

    inline uint8_t mem_r8(uint16_t seg, uint16_t off) {
        const uint32_t lin = ((static_cast<uint32_t>(seg) << 4) + static_cast<uint32_t>(off)) & 0xFFFFFu;
        if (__builtin_expect(lin < 0xA0000u, 1)) return ram_ptr_[lin];
        if (lin < 0xB0000u) return vga.mem_read(static_cast<uint16_t>(lin - 0xA0000u));
        if (lin >= 0xD0000u && lin < 0xE0000u) return ems_read8_fast(static_cast<uint16_t>(lin - 0xD0000u));
        return ram_ptr_[lin];
    }
    inline void mem_w8(uint16_t seg, uint16_t off, uint8_t val) {
        const uint32_t lin = ((static_cast<uint32_t>(seg) << 4) + static_cast<uint32_t>(off)) & 0xFFFFFu;
        if (__builtin_expect(lin < 0xA0000u, 1)) { ram_ptr_[lin] = val; return; }
        if (lin < 0xB0000u) { vga.mem_write(static_cast<uint16_t>(lin - 0xA0000u), val); return; }
        if (lin >= 0xD0000u && lin < 0xE0000u) { ems_write8_fast(static_cast<uint16_t>(lin - 0xD0000u), val); return; }
        ram_ptr_[lin] = val;
    }
    inline uint16_t mem_r16(uint16_t seg, uint16_t off) {
        const uint32_t lin = ((static_cast<uint32_t>(seg) << 4) + static_cast<uint32_t>(off)) & 0xFFFFFu;
        if (__builtin_expect((lin - 0x0400u) < (0x9FFFFu - 0x0400u) && off != 0xFFFFu, 1)) {
            uint16_t v;
            std::memcpy(&v, ram_ptr_ + lin, 2);
            return v;
        }
        if (lin == 0x03EEu) return read_input_03ee();
        if (lin == 0x03F6u) return read_input_03f6();
        if (lin < 0x9FFFFu && off != 0xFFFFu) {
            uint16_t v;
            std::memcpy(&v, ram_ptr_ + lin, 2);
            return v;
        }
        if (lin >= 0xD0000u && lin < 0xDFFFEu && off != 0xFFFFu && ((lin & 0x3FFFu) < 0x3FFFu)) {
            const uint8_t* p = ems_slot_ptrs_[((lin - 0xD0000u) >> 14) & 3u];
            if (p) {
                uint16_t v;
                std::memcpy(&v, p + (lin & 0x3FFFu), 2);
                return v;
            }
            return 0u;
        }
        const uint8_t lo = mem_r8(seg, off);
        const uint8_t hi = mem_r8(seg, static_cast<uint16_t>(off + 1));
        return static_cast<uint16_t>(lo | (static_cast<uint16_t>(hi) << 8));
    }
    inline void mem_w16(uint16_t seg, uint16_t off, uint16_t val) {
        const uint32_t lin = ((static_cast<uint32_t>(seg) << 4) + static_cast<uint32_t>(off)) & 0xFFFFFu;
        if (__builtin_expect(lin < 0x9FFFFu && off != 0xFFFFu, 1)) {
            std::memcpy(ram_ptr_ + lin, &val, 2);
            return;
        }
        mem_w8(seg, off, static_cast<uint8_t>(val & 0xFFu));
        mem_w8(seg, static_cast<uint16_t>(off + 1), static_cast<uint8_t>(val >> 8));
    }
    inline uint32_t mem_r32(uint16_t seg, uint16_t off) {
        const uint16_t lo = mem_r16(seg, off);
        const uint16_t hi = mem_r16(seg, static_cast<uint16_t>(off + 2));
        return static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16);
    }
    inline void mem_w32(uint16_t seg, uint16_t off, uint32_t val) {
        mem_w16(seg, off, static_cast<uint16_t>(val & 0xFFFFu));
        mem_w16(seg, static_cast<uint16_t>(off + 2), static_cast<uint16_t>(val >> 16));
    }

    // Accelerated REP MOVS / REP STOS helpers (4-plane VGA memmove/memset + direct RAM)
    void rep_movsb(uint16_t src_seg);
    void rep_movsw(uint16_t src_seg);
    void rep_stosb();
    void rep_stosw();

    // Stack helpers
    inline void push16(uint16_t val) {
        cpu.set_sp(static_cast<uint16_t>(cpu.sp() - 2));
        mem_w16(cpu.ss, cpu.sp(), val);
    }
    inline uint16_t pop16() {
        uint16_t val = mem_r16(cpu.ss, cpu.sp());
        cpu.set_sp(static_cast<uint16_t>(cpu.sp() + 2));
        return val;
    }
    inline void push32(uint32_t val) {
        cpu.set_sp(static_cast<uint16_t>(cpu.sp() - 4));
        mem_w32(cpu.ss, cpu.sp(), val);
    }
    inline uint32_t pop32() {
        uint32_t val = mem_r32(cpu.ss, cpu.sp());
        cpu.set_sp(static_cast<uint16_t>(cpu.sp() + 4));
        return val;
    }

    // Hardware port & software interrupt entry points called by lifted code
    uint8_t io_in8(uint16_t port);
    uint16_t io_in16(uint16_t port);
    void io_out8(uint16_t port, uint8_t val);
    void io_out16(uint16_t port, uint16_t val);
    void handle_int(uint8_t vector);

    // Cooperative tick: inline counter fast-path (avoids millions of out-of-line calls/sec on ARM32!)
    inline void poll_yield(bool force_tick = false) {
        if (__builtin_expect(!force_tick && ++yield_budget < yield_interval, 1)) return;
        poll_yield_slow(force_tick);
    }
    inline void poll_yield_at(uint16_t cs, uint16_t ip, bool force_tick = false) {
        if (__builtin_expect(!force_tick && ++yield_budget < yield_interval, 1)) return;
        poll_yield_slow_at(cs, ip, force_tick);
    }
    void poll_yield_slow(bool force_tick);
    void poll_yield_slow_at(uint16_t cs, uint16_t ip, bool force_tick);

    // Emulator-grade full-machine Instant Save State API (A/B rotation + CRC32 + Boot-Loop Guard)
    void configure_instant_save(const std::string& dir, bool enabled, uint32_t auto_interval_sec = 30);
    void request_instant_save(bool sync_flush = false);
    void request_return_to_title();
    bool try_restore_latest_instant_save();
    void clear_instant_save_states();
    void flush_pending_instant_save();
    bool can_capture_instant_save_now() const;
    bool has_valid_instant_save() const;
    uint64_t instant_save_count() const { return instant_save_count_; }

    // Indirect call/jmp dispatcher for lifted code
    void call_far_indirect(uint16_t target_cs, uint16_t target_ip, uint16_t ret_cs, uint16_t ret_ip);
    void call_near_indirect(uint16_t target_ip, uint16_t ret_ip);
    void jump_dispatch(uint16_t target_cs, uint16_t target_ip);
    // Clean-room x86-16 safety fallback interpreter for any rare unlifted target
    bool fallback_interpret(uint16_t cs, uint16_t ip);

    // Play a WAV SFX by 0-based table index (0120:0000 table, used by clean-room modules)
    void play_wav_index(uint16_t index);

    // Optional L-trigger fast dash assist in ORFIELD (sets ds:0x005c when LShift held)
    bool dash_assist_enabled = true;
    // Reset pacing clock baseline cleanly (e.g. after PS Vita resume from suspend)
    void reset_pacing_clock();

    // Direct access to the 3048-byte shared game state (at 0060:0000)
    uint8_t* shared_state() { return ram.data() + (static_cast<uint32_t>(kStateSeg) << 4); }
    const uint8_t* shared_state() const { return ram.data() + (static_cast<uint32_t>(kStateSeg) << 4); }
    uint16_t next_module_id() const;
    void set_next_module_id(uint16_t id);

    // EMS direct helpers (for clean-room modules & HAL)
    int ems_alloc_pages(int num_pages);
    void ems_free_handle(int handle);
    uint8_t* ems_handle_page_ptr(int handle, int logical_page);

    // Clean-room native fast-paths for ORFIELD's EMS tag mapper & Overworld FMAPxx bulk copy
    bool try_orfield_fast_ems_map_all();
    bool try_orfield_fast_ems_map_one();
    bool try_orfield_fast_load_fmap();

    // 60Hz Smooth-Scroll 3-layer separation (read-only hooks, zero game RAM/save mutation)
    struct OrfieldSpriteLayer {
        bool valid = false;
        uint16_t page_base = 0; // 0x0000 or 0x8000
        int16_t hx0 = 0, hy0 = 0, hw = 0, hh = 0;
        int16_t fx0 = 0, fy0 = 0, fw = 0, fh = 0;
        bool has_fg = false;
        uint64_t capture_seq = 0;
        std::vector<uint8_t> hero_idx;
        std::vector<uint8_t> hero_mask;
        std::vector<uint8_t> under_hero_idx;
        std::vector<uint8_t> fg_idx;
        std::vector<uint8_t> fg_mask;
    };
    struct OrfieldSmoothStep {
        bool active = false;
        bool hero_only = false;   // false: camera pans (dx,dy), hero locked; true: bg static, hero glides (dx,dy)
        int16_t dx = 0;           // pixel step (+right/-left)
        int16_t dy = 0;           // pixel step (+down/-up)
        uint8_t step_frames = 1;  // exact 60Hz hold duration K (4/2 Overworld, 5/3 Town, 1 Turbo)
        uint64_t flip_seq = 0;    // vga.flip_count() when step became visible
        uint16_t map_id = 0xFFFFu;
    };
    void orfield_on_sprites_begin();
    void orfield_on_fg_npcs_end();
    void orfield_on_sprites_end();
    void orfield_on_sprite_draw_enter();
    void orfield_on_sprite_draw_exit();
    void orfield_arm_overworld_scroll(int16_t dx, int16_t dy);
    void reset_smooth_scroll_state();
    const OrfieldSmoothStep& smooth_scroll_step() const { return smooth_step_; }
    const OrfieldSpriteLayer& page_sprite_layer(uint16_t display_start) const {
        return page_layers_[(display_start >> 15) & 1u];
    }

    // Read an asset directly from OR.DAT by 8.3 name (for HAL preload & clean-room modules)
    bool read_or_dat_entry(const std::string& name, std::vector<uint8_t>& out) const;

    // Input injection & read-aware quick-tap buffering helpers
    void notify_input_edges(uint16_t edge_mask);
    void update_input_keys(uint16_t held_mask);
    void clear_input_queue();
    uint16_t consume_clean_edges();
    uint16_t phys_held_keys() const { return phys_held_keys_; }
    uint16_t read_input_03ee();
    uint16_t read_input_03f6();

    // Log diagnostic message
    void log_msg(const std::string& msg) const;

private:
    struct EmsHandle {
        bool in_use = false;
        std::vector<int> physical_pages; // indices into ems_storage_ (each 16 KiB)
    };
    struct DosHeapBlock {
        uint16_t seg = 0;
        uint16_t paragraphs = 0;
        bool allocated = false;
    };
    struct TimerSlot {
        bool active = false;
        uint16_t cs = 0;
        uint16_t ip = 0;
        uint16_t freq_hz = 60;
        uint32_t accum = 0;
    };

    uint8_t ems_read8(uint16_t frame_off) const;
    void ems_write8(uint16_t frame_off, uint8_t val);
    void refresh_ems_ptrs();

    void int21_dos();
    void int67_ems();
    void intf0_cdda();
    void intf1_timer();
    void intf2_sfx();
    void int33_mouse();

    void run_60hz_timer_and_input(bool at_clean_boundary = false);
    void flush_present();
    void fire_60hz_tick(bool at_clean_boundary = false);
    bool capture_and_dispatch_snapshot(uint16_t resume_cs, uint16_t resume_ip, bool sync_flush);
    uint32_t compute_module_fingerprint(const std::string& dat_filename);
    void reset_module_heap(uint16_t first_free_seg);
    uint16_t dos_alloc_paragraphs(uint16_t paragraphs, uint16_t& max_avail);
    bool dos_free_segment(uint16_t seg);
    bool dos_resize_segment(uint16_t seg, uint16_t new_paragraphs, uint16_t& max_avail);

    std::string resolve_dos_path(const std::string& dos_path, bool for_write) const;
    void close_module_files();

    // Cached direct pointers for hot-path mem_r8/mem_w8/mem_r16/mem_w16
    uint8_t* ram_ptr_ = nullptr;
    std::array<uint8_t*, 4> ems_slot_ptrs_{{nullptr, nullptr, nullptr, nullptr}};

    // Direct inline VBlank & cooperative 60Hz pacing state (zero hash lookups!)
    bool vb_in_retrace_ = false;
    bool vb_saw_active_ = false;
    uint64_t pace_last_present_us_ = 0;
    uint32_t pace_last_vga_seq_ = 0;
    uint32_t pace_last_io_seq_ = 0;
    uint32_t io_activity_seq_ = 0;
    uint32_t pace_idle_yields_ = 0;
    uint64_t pace_last_reg_sig_ = 0;
    bool pace_pending_present_ = false;
    uint64_t pace_pending_since_us_ = 0;

    // EMS storage (256 * 16 KiB = 4 MiB)
    std::vector<uint8_t> ems_storage_;
    std::array<bool, kMaxEmsPages> ems_page_used_{};
    std::array<EmsHandle, kMaxEmsHandles> ems_handles_{};
    std::array<int, 4> ems_window_{{-1, -1, -1, -1}}; // 4 physical 16KB slots at D000..DC00
    std::array<int, 4> ems_saved_window_{{-1, -1, -1, -1}};

    // Persistent OR.DAT info
    std::string or_dat_path_;
    int or_dat_dos_handle_ = 5;
    std::unordered_map<std::string, std::pair<uint32_t, uint32_t>> or_index_;

    // DOS file table (handles 0..4 reserved, 5=OR.DAT, 6..63 dynamic)
    std::array<std::FILE*, 64> dos_files_{};
    std::array<std::string, 64> dos_atomic_tmp_{};
    std::array<std::string, 64> dos_atomic_dst_{};
    uint16_t dta_seg_ = 0;
    uint16_t dta_off_ = 0;

    // DOS paragraph heap blocks (above loaded module)
    std::vector<DosHeapBlock> heap_blocks_;

    // Timer callbacks registered via INT F1h
    std::array<TimerSlot, 8> timers_{};
    bool in_timer_cb_ = false;
    uint64_t last_tick_us_ = 0;

    // SFX callback registered via INT F2h
    uint16_t sfx_cb_cs_ = 0;
    uint16_t sfx_cb_ip_ = 0;
    int font_ems_handle_ = -1;
    int wav_ems_handle_ = -1;
    std::vector<uint8_t> wav_flat_copy_; // flat 967KB copy for direct AudioEngine SFX mixing

    // Instant Save State runtime scheduling & boot-loop guard
    uint64_t auto_save_interval_us_ = 30000000ull;
    uint64_t last_autosave_us_ = 0;
    uint64_t last_autosave_tick_ = 0;
    uint64_t instant_save_count_ = 0;
    uint32_t snapshot_seq_ = 0;
    uint32_t active_module_fingerprint_ = 0;
    uint32_t resume_guard_ticks_ = 0;
    bool snapshot_pending_ = false;
    bool snapshot_sync_ = false;
    bool quit_after_snapshot_ = false;

    // Keyboard edge detection & read-aware quick-tap FIFO (zero dropped quick taps!)
    static constexpr int kTapFifoCap = 6;
    struct TapEvent {
        uint16_t mask = 0;
        uint8_t ttl = 0;
    };
    std::array<TapEvent, kTapFifoCap> tap_fifo_{};
    int tap_fifo_len_ = 0;
    uint16_t prev_held_keys_ = 0;
    uint16_t phys_held_keys_ = 0;
    uint16_t external_edges_ = 0;
    uint16_t clean_edge_latch_ = 0;
    uint16_t last_03ee_delivered_ = 0;
    uint16_t pending_03f6_tap_ = 0;
    uint8_t pending_03f6_ttl_ = 0;

    // Module registry
    std::unordered_map<int, ModuleDescriptor> modules_;

    // Dev oracle tracking of any unlifted targets
    std::unordered_map<uint32_t, bool> logged_missing_targets_;

    // 60Hz Smooth-Scroll 3-layer capture state (per VGA page 0x0000 / 0x8000)
    OrfieldSpriteLayer page_layers_[2]{};
    OrfieldSmoothStep smooth_step_{};
    uint64_t smooth_last_flip_seq_ = 0;
    uint64_t sprite_capture_seq_ = 0;
    int16_t smooth_prev_cam_x_ = 0;
    int16_t smooth_prev_cam_y_ = 0;
    uint16_t smooth_prev_hero_tx_ = 0;
    uint16_t smooth_prev_hero_ty_ = 0;
    uint16_t smooth_prev_cam_map_ = 0xFFFFu;
    bool smooth_prev_cam_valid_ = false;
    int16_t smooth_prev_hero_sx_ = 0;
    int16_t smooth_prev_hero_sy_ = 0;
    bool smooth_prev_hero_svalid_ = false;
    uint8_t smooth_prev_pal_[16][3]{};
    bool smooth_prev_pal_valid_ = false;
    int16_t ow_scroll_dx_ = 0;
    int16_t ow_scroll_dy_ = 0;
    uint8_t ow_scroll_flips_left_ = 0;
    uint16_t sprite_cap_page_ = 0;
    bool sprite_cap_in_hero_ = false;
    bool sprite_cap_in_fg_ = false;
    std::array<std::vector<uint8_t>, 4> hero_before_planes_{};
    std::vector<uint8_t> hero_write_mask_;
    std::vector<uint8_t> fg_write_mask_;
    uint16_t hero_mask_dirty_min_ = 0xFFFFu;
    uint16_t hero_mask_dirty_max_ = 0u;
    uint16_t fg_mask_dirty_min_ = 0xFFFFu;
    uint16_t fg_mask_dirty_max_ = 0u;
};

} // namespace orfd::recomp
