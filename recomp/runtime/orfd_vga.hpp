#pragma once
#include <array>
#include <cstdint>

namespace orfd::recomp {

// Clean-room 640x400 16-color 4-plane VGA Mode 12h (with CRTC 400-line tweak).
// Supports all standard VGA planar read/write modes, latches, ALU ops, bit mask,
// CRTC display start address (double buffering / split / shake), 16-color DAC
// palette, and VBlank status polling.
class VgaDevice {
public:
    static constexpr int kWidth = 640;
    static constexpr int kHeight = 400;
    static constexpr int kRowBytes = 80; // 640 / 8

    VgaDevice();
    void reset();

    // CPU memory access for physical address 0xA0000..0xAFFFF (offset 0..0xFFFF)
    uint8_t mem_read(uint16_t offset);
    void mem_write(uint16_t offset, uint8_t value);

    // Bulk accelerated VGA REP MOVS/STOS helpers (50x faster ORFIELD/ORBTL scrolling & clears)
    bool fast_copy_vram_to_vram(uint16_t src_off, uint16_t dst_off, uint16_t count, bool df);
    bool fast_copy_ram_to_vram(const uint8_t* src, uint16_t dst_off, uint16_t count, bool df);
    bool fast_copy_vram_to_ram(uint16_t src_off, uint8_t* dst, uint16_t count, bool df);
    bool fast_fill_vram8(uint16_t dst_off, uint8_t val, uint16_t count, bool df);

    // x86 port I/O (0x3C0..0x3DF)
    uint8_t port_in8(uint16_t port);
    void port_out8(uint16_t port, uint8_t value);
    void port_out16(uint16_t port, uint16_t value);

    // Notify VBlank pulse (called from 60Hz frame loop)
    void advance_vblank_poll();

    // Scan out the currently displayed 640x400 page into a linear 8-bit indexed
    // framebuffer (values 0..15) and 16-entry ABGR8888 palette for Vita GPU P8_ABGR
    // or Desktop PPM/display.
    void render_indexed(uint8_t* out_indices, int out_stride) const;
    void fill_palette_abgr(uint32_t* out_abgr256) const;

    // Fast dirty tracking so Vita GPU only uploads changed textures/palettes
    bool vram_dirty() const { return vram_dirty_; }
    bool palette_dirty() const { return palette_dirty_; }
    void clear_dirty() { vram_dirty_ = false; palette_dirty_ = false; }
    void mark_all_rows_dirty() {
        for (int i = 0; i < 7; ++i) dirty_rows_[i] = ~0ull;
        vram_dirty_ = true;
    }
    const uint64_t* dirty_rows_mask() const { return dirty_rows_; }
    bool any_dirty_row() const {
        return (dirty_rows_[0] | dirty_rows_[1] | dirty_rows_[2] | dirty_rows_[3] |
                dirty_rows_[4] | dirty_rows_[5] | dirty_rows_[6]) != 0ull;
    }
    void clear_dirty_rows() { for (int i = 0; i < 7; ++i) dirty_rows_[i] = 0ull; }

    // 60Hz smooth scroll hint emitted by VRAM scroll blits (for GPU sub-pixel camera glide!)
    struct ScrollEvent {
        int16_t dx = 0;          // pixel delta of map viewport (+right, -left)
        int16_t dy = 0;          // pixel delta of map viewport (+down, -up)
        uint64_t flip_seq = 0;   // flip_count at which this scroll became visible
    };
    const ScrollEvent& last_scroll() const { return last_scroll_; }
    void clear_pending_scroll() { pending_scroll_dx_ = 0; pending_scroll_dy_ = 0; }

    // Optional hardware 1-bit pixel write-mask tracker (for exact 3-layer hero/foreground separation)
    void begin_write_mask(uint8_t* mask_32000, uint16_t page_base) {
        write_mask_buf_ = mask_32000;
        write_mask_page_ = page_base;
        write_mask_min_off_ = 0xFFFFu;
        write_mask_max_off_ = 0u;
    }
    void end_write_mask(uint16_t* out_min_off = nullptr, uint16_t* out_max_off = nullptr) {
        if (out_min_off) *out_min_off = write_mask_min_off_;
        if (out_max_off) *out_max_off = write_mask_max_off_;
        write_mask_buf_ = nullptr;
    }

    uint16_t display_start() const { return display_start_; }
    const std::array<uint8_t, 65536>& plane(int p) const { return planes_[p & 3]; }
    uint8_t dac_r(int i) const { return dac_[i & 255][0]; }
    uint8_t dac_g(int i) const { return dac_[i & 255][1]; }
    uint8_t dac_b(int i) const { return dac_[i & 255][2]; }

    // Counts CRTC start-address flips or VSync waits to pace frames cleanly
    uint64_t flip_count() const { return flip_count_; }
    uint64_t vsync_waits() const { return vsync_waits_; }

    // Complete deterministic VGA state snapshot for Instant Save States
    struct Snapshot {
        uint8_t planes[4][65536];
        uint8_t latch[4];
        uint8_t seq_index;
        uint8_t map_mask;
        uint8_t gc_index;
        uint8_t set_reset;
        uint8_t enable_set_reset;
        uint8_t color_compare;
        uint8_t data_rotate;
        uint8_t read_map_select;
        uint8_t gc_mode;
        uint8_t color_dont_care;
        uint8_t bit_mask;
        uint8_t crtc_index;
        uint8_t crtc_regs[32];
        uint16_t display_start;
        uint8_t attr_flipflop;
        uint8_t attr_index;
        uint8_t attr_palette[16];
        uint8_t dac_write_index;
        uint8_t dac_write_comp;
        uint8_t dac_read_index;
        uint8_t dac_read_comp;
        uint8_t dac[256][3];
    };
    void export_snapshot(Snapshot& out) const;
    void import_snapshot(const Snapshot& in);

private:
    std::array<std::array<uint8_t, 65536>, 4> planes_{};
    uint8_t latch_[4]{0, 0, 0, 0};

    // Sequencer (0x3C4 / 0x3C5)
    uint8_t seq_index_ = 0;
    uint8_t map_mask_ = 0x0F;

    // Graphics Controller (0x3CE / 0x3CF)
    uint8_t gc_index_ = 0;
    uint8_t set_reset_ = 0;
    uint8_t enable_set_reset_ = 0;
    uint8_t color_compare_ = 0;
    uint8_t data_rotate_ = 0;
    uint8_t read_map_select_ = 0;
    uint8_t gc_mode_ = 0;
    uint8_t color_dont_care_ = 0x0F;
    uint8_t bit_mask_ = 0xFF;

    // CRTC (0x3D4 / 0x3D5)
    uint8_t crtc_index_ = 0;
    uint8_t crtc_regs_[32]{};
    uint16_t display_start_ = 0;

    // Attribute controller (0x3C0 / 0x3C1)
    bool attr_flipflop_ = false;
    uint8_t attr_index_ = 0;
    uint8_t attr_palette_[16]{0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};

    // DAC (0x3C7 / 0x3C8 / 0x3C9)
    uint8_t dac_write_index_ = 0;
    uint8_t dac_write_comp_ = 0;
    uint8_t dac_read_index_ = 0;
    uint8_t dac_read_comp_ = 0;
    uint8_t dac_[256][3]{};

    // VBlank status toggle for port 0x3DA polling
    uint32_t vblank_poll_counter_ = 0;
    bool in_vblank_ = false;
    uint64_t flip_count_ = 0;
    uint64_t vsync_waits_ = 0;
    bool vram_dirty_ = true;
    bool palette_dirty_ = true;
    uint64_t dirty_rows_[7]{}; // 400-bit dirty scanline mask for active display page
    int16_t pending_scroll_dx_ = 0;
    int16_t pending_scroll_dy_ = 0;
    uint16_t pending_scroll_page_ = 0;
    ScrollEvent last_scroll_{};
    uint8_t* write_mask_buf_ = nullptr;
    uint16_t write_mask_page_ = 0;
    uint16_t write_mask_min_off_ = 0xFFFFu;
    uint16_t write_mask_max_off_ = 0u;

    inline void record_write_mask(uint16_t offset, uint8_t write_mode, uint8_t alu_op, uint8_t rot_val) {
        const uint16_t rel = static_cast<uint16_t>(offset - write_mask_page_);
        if (rel >= 32000u) return;
        uint8_t m = 0u;
        if (write_mode == 3u) {
            m = static_cast<uint8_t>(rot_val & bit_mask_);
        } else if (write_mode == 0u) {
            if (alu_op == 0u)      m = bit_mask_;
            else if (alu_op == 1u) m = static_cast<uint8_t>((~rot_val) & bit_mask_);
            else if (alu_op == 2u) m = static_cast<uint8_t>(rot_val & bit_mask_);
            else                   m = static_cast<uint8_t>(rot_val & bit_mask_);
        } else {
            m = bit_mask_;
        }
        if (m != 0u) {
            write_mask_buf_[rel] |= m;
            if (rel < write_mask_min_off_) write_mask_min_off_ = rel;
            if (rel > write_mask_max_off_) write_mask_max_off_ = rel;
        }
    }

    static inline uint32_t div80_fast(uint32_t v) {
        // Exact for all v in [0, 65535]: floor(v / 80) == (v * 52429u) >> 22 (zero __aeabi_uidiv on ARM32!)
        return (v * 52429u) >> 22;
    }

    inline void mark_offset_dirty(uint16_t offset) {
        const uint16_t rel = static_cast<uint16_t>(offset - display_start_);
        if (rel < 32000u) {
            const uint32_t row = div80_fast(rel);
            dirty_rows_[row >> 6] |= (1ull << (row & 63u));
        }
    }
    inline void mark_range_dirty(uint16_t start_off, uint32_t count) {
        if (count == 0) return;
        const uint16_t rel0 = static_cast<uint16_t>(start_off - display_start_);
        if (rel0 < 32000u) {
            if (count >= 32000u) {
                for (int i = 0; i < 7; ++i) dirty_rows_[i] = ~0ull;
                return;
            }
            const uint32_t r0 = div80_fast(rel0);
            uint32_t r1 = div80_fast(static_cast<uint32_t>(rel0) + count - 1u);
            if (r1 >= 400u) r1 = 399u;
            for (uint32_t r = r0; r <= r1; ++r) dirty_rows_[r >> 6] |= (1ull << (r & 63u));
        } else if (static_cast<uint32_t>(rel0) + count > 0x10000u) {
            const uint32_t wrapped_end = static_cast<uint32_t>(rel0) + count - 0x10000u;
            uint32_t r1 = div80_fast(wrapped_end - 1u);
            if (r1 >= 400u) r1 = 399u;
            for (uint32_t r = 0; r <= r1; ++r) dirty_rows_[r >> 6] |= (1ull << (r & 63u));
        }
    }
};

// Single-pass planar 640x400 -> A8B8G8R8 GPU scanout (ARM32 NEON accelerated on Vita)
// If dirty_rows != nullptr, only scanlines with bit set in dirty_rows[y>>6] are updated!
void render_vga_abgr32(const VgaDevice& vga, uint32_t* dst, int dst_stride_px,
                       const uint64_t* dirty_rows = nullptr);

} // namespace orfd::recomp
