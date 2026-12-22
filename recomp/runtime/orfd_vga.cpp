#include "orfd_vga.hpp"

#include <cstring>
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

namespace orfd::recomp {

// Monotonic counter incremented on every VGA VRAM write so HAL can avoid presenting mid-blit.
uint32_t g_orfd_vga_write_seq = 0;

VgaDevice::VgaDevice() { reset(); }

void VgaDevice::reset() {
    for (auto& p : planes_) p.fill(0);
    std::memset(latch_, 0, sizeof(latch_));
    seq_index_ = 0;
    map_mask_ = 0x0F;
    gc_index_ = 0;
    set_reset_ = 0;
    enable_set_reset_ = 0;
    color_compare_ = 0;
    data_rotate_ = 0;
    read_map_select_ = 0;
    gc_mode_ = 0;
    color_dont_care_ = 0x0F;
    bit_mask_ = 0xFF;
    crtc_index_ = 0;
    std::memset(crtc_regs_, 0, sizeof(crtc_regs_));
    display_start_ = 0;
    attr_flipflop_ = false;
    attr_index_ = 0;
    for (int i = 0; i < 16; ++i) attr_palette_[i] = static_cast<uint8_t>(i);
    dac_write_index_ = 0;
    dac_write_comp_ = 0;
    dac_read_index_ = 0;
    dac_read_comp_ = 0;
    std::memset(dac_, 0, sizeof(dac_));
    vblank_poll_counter_ = 0;
    in_vblank_ = false;
    flip_count_ = 0;
    vsync_waits_ = 0;
    vram_dirty_ = true;
    palette_dirty_ = true;
    mark_all_rows_dirty();
    pending_scroll_dx_ = pending_scroll_dy_ = 0;
    pending_scroll_page_ = 0;
    last_scroll_ = ScrollEvent{};
    write_mask_buf_ = nullptr;
    write_mask_page_ = 0;
    write_mask_min_off_ = 0xFFFFu;
    write_mask_max_off_ = 0u;
}

uint8_t VgaDevice::mem_read(uint16_t offset) {
    latch_[0] = planes_[0][offset];
    latch_[1] = planes_[1][offset];
    latch_[2] = planes_[2][offset];
    latch_[3] = planes_[3][offset];

    if ((gc_mode_ & 0x08u) == 0) {
        // Read Mode 0: direct plane read
        return latch_[read_map_select_ & 3u];
    }
    // Read Mode 1: color compare across planes
    uint8_t result = 0xFFu;
    for (int p = 0; p < 4; ++p) {
        if (color_dont_care_ & (1u << p)) {
            uint8_t cmp = (color_compare_ & (1u << p)) ? 0xFFu : 0x00u;
            result &= static_cast<uint8_t>(~(latch_[p] ^ cmp));
        }
    }
    return result;
}

void VgaDevice::mem_write(uint16_t offset, uint8_t value) {
    ++g_orfd_vga_write_seq;
    const uint8_t write_mode = gc_mode_ & 0x03u;
    const uint8_t mm = map_mask_;

    if (write_mode == 1) {
        // Write Mode 1: latch-to-VRAM copy (unrolled fast 4-plane VRAM blits)
        if (mm & 1u) planes_[0][offset] = latch_[0];
        if (mm & 2u) planes_[1][offset] = latch_[1];
        if (mm & 4u) planes_[2][offset] = latch_[2];
        if (mm & 8u) planes_[3][offset] = latch_[3];
        if (__builtin_expect(write_mask_buf_ != nullptr, 0)) {
            record_write_mask(offset, 1u, 0u, 0xFFu);
        }
        vram_dirty_ = true;
        mark_offset_dirty(offset);
        return;
    }

    const uint8_t rotate = data_rotate_ & 0x07u;
    const uint8_t alu_op = (data_rotate_ >> 3) & 0x03u;
    const uint8_t rot_val = rotate ? static_cast<uint8_t>((value >> rotate) | (value << (8 - rotate))) : value;
    if (__builtin_expect(write_mask_buf_ != nullptr, 0)) {
        record_write_mask(offset, write_mode, alu_op, rot_val);
    }

    if (write_mode == 0) {
        // Ultra-fast path: direct write (no set/reset, no ALU, full bitmask)
        if (enable_set_reset_ == 0 && alu_op == 0 && bit_mask_ == 0xFFu) {
            if (mm == 1u)      { planes_[0][offset] = rot_val; }
            else if (mm == 2u) { planes_[1][offset] = rot_val; }
            else if (mm == 4u) { planes_[2][offset] = rot_val; }
            else if (mm == 8u) { planes_[3][offset] = rot_val; }
            else {
                if (mm & 1u) planes_[0][offset] = rot_val;
                if (mm & 2u) planes_[1][offset] = rot_val;
                if (mm & 4u) planes_[2][offset] = rot_val;
                if (mm & 8u) planes_[3][offset] = rot_val;
            }
            vram_dirty_ = true;
            mark_offset_dirty(offset);
            return;
        }
        // Fast sprite-blitter path: Write Mode 0 with ALU AND/OR, full bitmask, no set/reset
        if (enable_set_reset_ == 0 && bit_mask_ == 0xFFu) {
            if (alu_op == 2) { // ALU OR (ORFIELD / ORBTL 4-plane sprite draw)
                if (mm & 1u) planes_[0][offset] = static_cast<uint8_t>(rot_val | latch_[0]);
                if (mm & 2u) planes_[1][offset] = static_cast<uint8_t>(rot_val | latch_[1]);
                if (mm & 4u) planes_[2][offset] = static_cast<uint8_t>(rot_val | latch_[2]);
                if (mm & 8u) planes_[3][offset] = static_cast<uint8_t>(rot_val | latch_[3]);
                vram_dirty_ = true;
                mark_offset_dirty(offset);
                return;
            }
            if (alu_op == 1) { // ALU AND (sprite mask clear)
                if (mm & 1u) planes_[0][offset] = static_cast<uint8_t>(rot_val & latch_[0]);
                if (mm & 2u) planes_[1][offset] = static_cast<uint8_t>(rot_val & latch_[1]);
                if (mm & 4u) planes_[2][offset] = static_cast<uint8_t>(rot_val & latch_[2]);
                if (mm & 8u) planes_[3][offset] = static_cast<uint8_t>(rot_val & latch_[3]);
                vram_dirty_ = true;
                mark_offset_dirty(offset);
                return;
            }
        }
        const uint8_t mask = bit_mask_;
        const uint8_t inv_mask = static_cast<uint8_t>(~mask);
        for (int p = 0; p < 4; ++p) {
            const uint8_t bit = static_cast<uint8_t>(1u << p);
            if (!(mm & bit)) continue;
            uint8_t src = (enable_set_reset_ & bit) ? ((set_reset_ & bit) ? 0xFFu : 0x00u) : rot_val;
            if (alu_op == 1) src = static_cast<uint8_t>(src & latch_[p]);
            else if (alu_op == 2) src = static_cast<uint8_t>(src | latch_[p]);
            else if (alu_op == 3) src = static_cast<uint8_t>(src ^ latch_[p]);
            planes_[p][offset] = static_cast<uint8_t>((src & mask) | (latch_[p] & inv_mask));
        }
    } else if (write_mode == 3) {
        // Write Mode 3: rotated CPU data AND bit_mask forms effective mask; color from set_reset
        const uint8_t mask = static_cast<uint8_t>(rot_val & bit_mask_);
        const uint8_t inv_mask = static_cast<uint8_t>(~mask);
        if (alu_op == 0) {
            if (mm & 1u) planes_[0][offset] = static_cast<uint8_t>(((set_reset_ & 1u) ? mask : 0u) | (latch_[0] & inv_mask));
            if (mm & 2u) planes_[1][offset] = static_cast<uint8_t>(((set_reset_ & 2u) ? mask : 0u) | (latch_[1] & inv_mask));
            if (mm & 4u) planes_[2][offset] = static_cast<uint8_t>(((set_reset_ & 4u) ? mask : 0u) | (latch_[2] & inv_mask));
            if (mm & 8u) planes_[3][offset] = static_cast<uint8_t>(((set_reset_ & 8u) ? mask : 0u) | (latch_[3] & inv_mask));
        } else {
            for (int p = 0; p < 4; ++p) {
                const uint8_t bit = static_cast<uint8_t>(1u << p);
                if (!(mm & bit)) continue;
                uint8_t src = (set_reset_ & bit) ? 0xFFu : 0x00u;
                if (alu_op == 1) src = static_cast<uint8_t>(src & latch_[p]);
                else if (alu_op == 2) src = static_cast<uint8_t>(src | latch_[p]);
                else if (alu_op == 3) src = static_cast<uint8_t>(src ^ latch_[p]);
                planes_[p][offset] = static_cast<uint8_t>((src & mask) | (latch_[p] & inv_mask));
            }
        }
    } else {
        // Write Mode 2: lower 4 bits of CPU data supply solid plane color
        const uint8_t mask = bit_mask_;
        const uint8_t inv_mask = static_cast<uint8_t>(~mask);
        for (int p = 0; p < 4; ++p) {
            const uint8_t bit = static_cast<uint8_t>(1u << p);
            if (!(mm & bit)) continue;
            uint8_t src = (value & bit) ? 0xFFu : 0x00u;
            if (alu_op == 1) src = static_cast<uint8_t>(src & latch_[p]);
            else if (alu_op == 2) src = static_cast<uint8_t>(src | latch_[p]);
            else if (alu_op == 3) src = static_cast<uint8_t>(src ^ latch_[p]);
            planes_[p][offset] = static_cast<uint8_t>((src & mask) | (latch_[p] & inv_mask));
        }
    }
    vram_dirty_ = true;
    mark_offset_dirty(offset);
}

bool VgaDevice::fast_copy_vram_to_vram(uint16_t src_off, uint16_t dst_off, uint16_t count, bool df) {
    // Fast 4-plane VRAM-to-VRAM scroll blit for VGA Write Mode 1 (latch copy)
    if ((gc_mode_ & 0x03u) != 1u || count == 0) return false;
    uint32_t s_start, d_start;
    uint16_t last_src;
    if (!df) {
        if (static_cast<uint32_t>(src_off) + count > 0x10000u ||
            static_cast<uint32_t>(dst_off) + count > 0x10000u) return false;
        s_start = src_off;
        d_start = dst_off;
        // Reject forward RLE self-repeating overlap (dst inside (src, src+count))
        if (d_start > s_start && d_start < s_start + count) return false;
        last_src = static_cast<uint16_t>(s_start + count - 1u);
    } else {
        if (static_cast<uint32_t>(src_off) + 1u < count ||
            static_cast<uint32_t>(dst_off) + 1u < count) return false;
        s_start = static_cast<uint32_t>(src_off) + 1u - count;
        d_start = static_cast<uint32_t>(dst_off) + 1u - count;
        // Reject backward RLE self-repeating overlap (dst < src && src < dst+count)
        if (d_start < s_start && s_start < d_start + count) return false;
        last_src = static_cast<uint16_t>(s_start);
    }
    // Capture final latch state from last read byte BEFORE overwrite (exact hardware semantics)
    const uint8_t l0 = planes_[0][last_src];
    const uint8_t l1 = planes_[1][last_src];
    const uint8_t l2 = planes_[2][last_src];
    const uint8_t l3 = planes_[3][last_src];
    const uint8_t mm = map_mask_;
    if (mm & 1u) std::memmove(planes_[0].data() + d_start, planes_[0].data() + s_start, count);
    if (mm & 2u) std::memmove(planes_[1].data() + d_start, planes_[1].data() + s_start, count);
    if (mm & 4u) std::memmove(planes_[2].data() + d_start, planes_[2].data() + s_start, count);
    if (mm & 8u) std::memmove(planes_[3].data() + d_start, planes_[3].data() + s_start, count);
    latch_[0] = l0; latch_[1] = l1; latch_[2] = l2; latch_[3] = l3;
    g_orfd_vga_write_seq += count;
    vram_dirty_ = true;
    mark_range_dirty(static_cast<uint16_t>(d_start), count);

    // Detect full-page directional map scroll blits (ORFIELD fn_65/66/67/68: 8px or 16px shift)
    // so GPU display can smoothly interpolate sub-pixel camera motion at 60.0 Hz!
    const uint16_t page_base = static_cast<uint16_t>(d_start & 0x8000u);
    if (page_base == static_cast<uint16_t>(s_start & 0x8000u)) {
        const int32_t diff = static_cast<int32_t>(s_start) - static_cast<int32_t>(d_start);
        if (count == 0x7D00u - 0x0500u && (diff == 0x0500 || diff == -0x0500)) {
            pending_scroll_dx_ = 0;
            pending_scroll_dy_ = (diff > 0) ? 16 : -16;
            pending_scroll_page_ = page_base;
        } else if (count == 0x7D00u - 0x0280u && (diff == 0x0280 || diff == -0x0280)) {
            pending_scroll_dx_ = 0;
            pending_scroll_dy_ = (diff > 0) ? 8 : -8;
            pending_scroll_page_ = page_base;
        } else if ((count == 78u || count == 79u) && (diff == 1 || diff == -1 || diff == 2 || diff == -2)) {
            pending_scroll_dx_ = static_cast<int16_t>(diff * 8);
            pending_scroll_dy_ = 0;
            pending_scroll_page_ = page_base;
        }
    }
    return true;
}

bool VgaDevice::fast_copy_ram_to_vram(const uint8_t* src, uint16_t dst_off, uint16_t count, bool df) {
    // Direct Write Mode 0 copy (no set/reset, no rotate/ALU, full bitmask)
    if (df || count == 0) return false;
    if ((gc_mode_ & 0x03u) != 0u || enable_set_reset_ != 0u || (data_rotate_ & 0x1Fu) != 0u || bit_mask_ != 0xFFu) {
        return false;
    }
    if (static_cast<uint32_t>(dst_off) + count > 0x10000u) return false;
    const uint8_t mm = map_mask_;
    if (mm == 1u)      std::memcpy(planes_[0].data() + dst_off, src, count);
    else if (mm == 2u) std::memcpy(planes_[1].data() + dst_off, src, count);
    else if (mm == 4u) std::memcpy(planes_[2].data() + dst_off, src, count);
    else if (mm == 8u) std::memcpy(planes_[3].data() + dst_off, src, count);
    else {
        if (mm & 1u) std::memcpy(planes_[0].data() + dst_off, src, count);
        if (mm & 2u) std::memcpy(planes_[1].data() + dst_off, src, count);
        if (mm & 4u) std::memcpy(planes_[2].data() + dst_off, src, count);
        if (mm & 8u) std::memcpy(planes_[3].data() + dst_off, src, count);
    }
    if (__builtin_expect(write_mask_buf_ != nullptr, 0)) {
        const uint16_t rel0 = static_cast<uint16_t>(dst_off - write_mask_page_);
        if (rel0 < 32000u) {
            const uint32_t span = (static_cast<uint32_t>(rel0) + count <= 32000u)
                                      ? count
                                      : (32000u - rel0);
            if (span > 0u) {
                std::memset(write_mask_buf_ + rel0, 0xFF, span);
                if (rel0 < write_mask_min_off_) write_mask_min_off_ = rel0;
                const uint16_t rel_end = static_cast<uint16_t>(rel0 + span - 1u);
                if (rel_end > write_mask_max_off_) write_mask_max_off_ = rel_end;
            }
        }
    }
    g_orfd_vga_write_seq += count;
    vram_dirty_ = true;
    mark_range_dirty(dst_off, count);
    return true;
}

bool VgaDevice::fast_copy_vram_to_ram(uint16_t src_off, uint8_t* dst, uint16_t count, bool df) {
    if (df || count == 0) return false;
    if ((gc_mode_ & 0x08u) != 0u) return false; // Read Mode 0 only
    if (static_cast<uint32_t>(src_off) + count > 0x10000u) return false;
    const uint8_t p = read_map_select_ & 3u;
    std::memcpy(dst, planes_[p].data() + src_off, count);
    const uint16_t last = static_cast<uint16_t>(src_off + count - 1u);
    latch_[0] = planes_[0][last];
    latch_[1] = planes_[1][last];
    latch_[2] = planes_[2][last];
    latch_[3] = planes_[3][last];
    return true;
}

bool VgaDevice::fast_fill_vram8(uint16_t dst_off, uint8_t val, uint16_t count, bool df) {
    if (count == 0) return false;
    if ((gc_mode_ & 0x03u) != 0u || enable_set_reset_ != 0u || (data_rotate_ & 0x1Fu) != 0u || bit_mask_ != 0xFFu) {
        return false;
    }
    uint32_t d_start;
    if (!df) {
        if (static_cast<uint32_t>(dst_off) + count > 0x10000u) return false;
        d_start = dst_off;
    } else {
        if (static_cast<uint32_t>(dst_off) + 1u < count) return false;
        d_start = static_cast<uint32_t>(dst_off) + 1u - count;
    }
    const uint8_t mm = map_mask_;
    if (mm & 1u) std::memset(planes_[0].data() + d_start, val, count);
    if (mm & 2u) std::memset(planes_[1].data() + d_start, val, count);
    if (mm & 4u) std::memset(planes_[2].data() + d_start, val, count);
    if (mm & 8u) std::memset(planes_[3].data() + d_start, val, count);
    g_orfd_vga_write_seq += count;
    vram_dirty_ = true;
    mark_range_dirty(static_cast<uint16_t>(d_start), count);
    return true;
}

uint8_t VgaDevice::port_in8(uint16_t port) {
    switch (port) {
        case 0x3C5:
            if (seq_index_ == 0x02) return map_mask_;
            return 0;
        case 0x3C9: {
            uint8_t v = dac_[dac_read_index_][dac_read_comp_];
            if (++dac_read_comp_ >= 3) {
                dac_read_comp_ = 0;
                dac_read_index_ = static_cast<uint8_t>(dac_read_index_ + 1);
            }
            return v;
        }
        case 0x3CF:
            switch (gc_index_) {
                case 0: return set_reset_;
                case 1: return enable_set_reset_;
                case 2: return color_compare_;
                case 3: return data_rotate_;
                case 4: return read_map_select_;
                case 5: return gc_mode_;
                case 7: return color_dont_care_;
                case 8: return bit_mask_;
                default: return 0;
            }
        case 0x3D5:
            return crtc_regs_[crtc_index_ & 31u];
        case 0x3DA: {
            attr_flipflop_ = false;
            // Classic DOS wait-for-retrace loop polls:
            //   1) while (in(0x3da) & 8) {}   // wait until active display
            //   2) while (!(in(0x3da) & 8)) {} // wait until retrace starts
            // Toggle cleanly every poll so polling never stalls while counting waits.
            in_vblank_ = !in_vblank_;
            if (in_vblank_) ++vsync_waits_;
            return in_vblank_ ? 0x09u : 0x00u;
        }
        default:
            return 0xFFu;
    }
}

void VgaDevice::port_out8(uint16_t port, uint8_t value) {
    switch (port) {
        case 0x3C0:
            if (!attr_flipflop_) {
                attr_index_ = value & 0x1Fu;
            } else {
                if (attr_index_ < 16) {
                    const uint8_t nv = value & 0x3Fu;
                    if (attr_palette_[attr_index_] != nv) {
                        attr_palette_[attr_index_] = nv;
                        palette_dirty_ = true;
                    }
                }
            }
            attr_flipflop_ = !attr_flipflop_;
            break;
        case 0x3C4:
            seq_index_ = value;
            break;
        case 0x3C5:
            if (seq_index_ == 0x02) map_mask_ = value & 0x0Fu;
            break;
        case 0x3C7:
            dac_read_index_ = value;
            dac_read_comp_ = 0;
            break;
        case 0x3C8:
            dac_write_index_ = value;
            dac_write_comp_ = 0;
            break;
        case 0x3C9: {
            const uint8_t nv = value & 0x3Fu;
            if (dac_[dac_write_index_][dac_write_comp_] != nv) {
                dac_[dac_write_index_][dac_write_comp_] = nv;
                palette_dirty_ = true;
            }
            if (++dac_write_comp_ >= 3) {
                dac_write_comp_ = 0;
                dac_write_index_ = static_cast<uint8_t>(dac_write_index_ + 1);
            }
            break;
        }
        case 0x3CE:
            gc_index_ = value;
            break;
        case 0x3CF:
            switch (gc_index_) {
                case 0: set_reset_ = value & 0x0Fu; break;
                case 1: enable_set_reset_ = value & 0x0Fu; break;
                case 2: color_compare_ = value & 0x0Fu; break;
                case 3: data_rotate_ = value & 0x1Fu; break;
                case 4: read_map_select_ = value & 0x03u; break;
                case 5: gc_mode_ = value; break;
                case 7: color_dont_care_ = value & 0x0Fu; break;
                case 8: bit_mask_ = value; break;
                default: break;
            }
            break;
        case 0x3D4:
            crtc_index_ = value;
            break;
        case 0x3D5: {
            const uint8_t idx = crtc_index_ & 31u;
            crtc_regs_[idx] = value;
            if (idx == 0x0C || idx == 0x0D) {
                const uint16_t next = static_cast<uint16_t>(
                    (static_cast<uint16_t>(crtc_regs_[0x0C]) << 8) | crtc_regs_[0x0D]);
                if (next != display_start_) {
                    display_start_ = next;
                    ++flip_count_;
                    mark_all_rows_dirty();
                    if ((pending_scroll_dx_ != 0 || pending_scroll_dy_ != 0) &&
                        (next & 0x8000u) == pending_scroll_page_) {
                        last_scroll_.dx = pending_scroll_dx_;
                        last_scroll_.dy = pending_scroll_dy_;
                        last_scroll_.flip_seq = flip_count_;
                    } else {
                        last_scroll_.dx = 0;
                        last_scroll_.dy = 0;
                    }
                    pending_scroll_dx_ = 0;
                    pending_scroll_dy_ = 0;
                }
            }
            break;
        }
        default:
            break;
    }
}

void VgaDevice::port_out16(uint16_t port, uint16_t value) {
    port_out8(port, static_cast<uint8_t>(value & 0xFFu));
    port_out8(static_cast<uint16_t>(port + 1), static_cast<uint8_t>(value >> 8));
}

void VgaDevice::advance_vblank_poll() {
    ++vblank_poll_counter_;
}

void VgaDevice::render_indexed(uint8_t* out_indices, int out_stride) const {
    const uint8_t* p0 = planes_[0].data();
    const uint8_t* p1 = planes_[1].data();
    const uint8_t* p2 = planes_[2].data();
    const uint8_t* p3 = planes_[3].data();

    // Fast byte-to-8-pixels lookup table using nibble expansion (zero branches!).
    // Each nibble 0..15 expands into 4 bytes (bit 3..0) with plane weight 1/2/4/8.
    static uint32_t lut0[16], lut1[16], lut2[16], lut3[16];
    static bool lut_init = false;
    if (!lut_init) {
        for (int n = 0; n < 16; ++n) {
            uint32_t v0 = 0;
            for (int b = 0; b < 4; ++b) {
                if (n & (8 >> b)) v0 |= (1u << (b * 8));
            }
            lut0[n] = v0;
            lut1[n] = v0 << 1;
            lut2[n] = v0 << 2;
            lut3[n] = v0 << 3;
        }
        lut_init = true;
    }

    uint16_t addr = display_start_;
    for (int y = 0; y < kHeight; ++y) {
        uint32_t* dst32 = reinterpret_cast<uint32_t*>(out_indices + y * out_stride);
        for (int bx = 0; bx < kRowBytes; ++bx) {
            const uint16_t a = static_cast<uint16_t>(addr + bx);
            const uint8_t b0 = p0[a], b1 = p1[a], b2 = p2[a], b3 = p3[a];
            dst32[bx * 2 + 0] = lut0[b0 >> 4] | lut1[b1 >> 4] | lut2[b2 >> 4] | lut3[b3 >> 4];
            dst32[bx * 2 + 1] = lut0[b0 & 15] | lut1[b1 & 15] | lut2[b2 & 15] | lut3[b3 & 15];
        }
        addr = static_cast<uint16_t>(addr + kRowBytes);
    }
}

void VgaDevice::fill_palette_abgr(uint32_t* out_abgr256) const {
    auto dac6_to_8 = [](uint8_t v) -> uint8_t {
        return static_cast<uint8_t>((v << 2) | (v >> 4));
    };
    for (int i = 0; i < 16; ++i) {
        const uint8_t di = attr_palette_[i];
        const uint32_t r = dac6_to_8(dac_[di][0]);
        const uint32_t g = dac6_to_8(dac_[di][1]);
        const uint32_t b = dac6_to_8(dac_[di][2]);
        out_abgr256[i] = 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    for (int i = 16; i < 256; ++i) out_abgr256[i] = 0xFF000000u;
}

// Single-pass planar 640x400 -> A8B8G8R8 GPU scanout (ARM32 NEON + optional dirty-row skip!)
void render_vga_abgr32(const VgaDevice& vga, uint32_t* dst, int dst_stride_px,
                       const uint64_t* dirty_rows) {
    static uint32_t lut0[16], lut1[16], lut2[16], lut3[16];
    static bool lut_init = false;
    if (!lut_init) {
        for (int n = 0; n < 16; ++n) {
            uint32_t v0 = 0;
            for (int b = 0; b < 4; ++b) {
                if (n & (8 >> b)) v0 |= (1u << (b * 8));
            }
            lut0[n] = v0;
            lut1[n] = v0 << 1;
            lut2[n] = v0 << 2;
            lut3[n] = v0 << 3;
        }
        lut_init = true;
    }

    uint32_t pal256[256];
    vga.fill_palette_abgr(pal256);
    // Keep the active 16-entry palette in a single 64-byte L1 cache line
    uint32_t pal[16];
    std::memcpy(pal, pal256, sizeof(pal));

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    // Pre-split 16-entry palette into R, G, B 16-byte tables for 2-instruction ARM NEON vtbl2!
    uint8_t pal_r[16], pal_g[16], pal_b[16];
    for (int i = 0; i < 16; ++i) {
        pal_r[i] = static_cast<uint8_t>(pal[i] & 0xFFu);
        pal_g[i] = static_cast<uint8_t>((pal[i] >> 8) & 0xFFu);
        pal_b[i] = static_cast<uint8_t>((pal[i] >> 16) & 0xFFu);
    }
    const uint8x8x2_t tbl_r = {{vld1_u8(pal_r), vld1_u8(pal_r + 8)}};
    const uint8x8x2_t tbl_g = {{vld1_u8(pal_g), vld1_u8(pal_g + 8)}};
    const uint8x8x2_t tbl_b = {{vld1_u8(pal_b), vld1_u8(pal_b + 8)}};
    const uint8x8_t v_alpha = vdup_n_u8(0xFFu);
#endif

    const uint8_t* p0 = vga.plane(0).data();
    const uint8_t* p1 = vga.plane(1).data();
    const uint8_t* p2 = vga.plane(2).data();
    const uint8_t* p3 = vga.plane(3).data();
    uint16_t addr = vga.display_start();

    for (int y = 0; y < VgaDevice::kHeight; ++y) {
        if (dirty_rows && ((dirty_rows[y >> 6] & (1ull << (y & 63))) == 0)) {
            addr = static_cast<uint16_t>(addr + VgaDevice::kRowBytes);
            continue;
        }
        uint32_t* row = dst + y * dst_stride_px;
        // Fast non-wrapping row path
        if (addr <= static_cast<uint16_t>(0x10000u - VgaDevice::kRowBytes)) {
            const uint8_t* r0 = p0 + addr;
            const uint8_t* r1 = p1 + addr;
            const uint8_t* r2 = p2 + addr;
            const uint8_t* r3 = p3 + addr;
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
            uint8_t* row8 = reinterpret_cast<uint8_t*>(row);
            for (int bx = 0; bx < VgaDevice::kRowBytes; ++bx) {
                const uint8_t a0 = r0[bx], a1 = r1[bx], a2 = r2[bx], a3 = r3[bx];
                const uint32_t hi = lut0[a0 >> 4] | lut1[a1 >> 4] | lut2[a2 >> 4] | lut3[a3 >> 4];
                const uint32_t lo = lut0[a0 & 15] | lut1[a1 & 15] | lut2[a2 & 15] | lut3[a3 & 15];
                const uint32x2_t pair = vcreate_u32(static_cast<uint64_t>(hi) | (static_cast<uint64_t>(lo) << 32));
                const uint8x8_t idx = vreinterpret_u8_u32(pair);
                uint8x8x4_t rgba;
                rgba.val[0] = vtbl2_u8(tbl_r, idx);
                rgba.val[1] = vtbl2_u8(tbl_g, idx);
                rgba.val[2] = vtbl2_u8(tbl_b, idx);
                rgba.val[3] = v_alpha;
                vst4_u8(row8, rgba); // Single 32-byte burst write (8 A8B8G8R8 pixels)
                row8 += 32;
            }
#else
            for (int bx = 0; bx < VgaDevice::kRowBytes; bx += 2) {
                const uint8_t a0 = r0[bx], a1 = r1[bx], a2 = r2[bx], a3 = r3[bx];
                const uint8_t c0 = r0[bx + 1], c1 = r1[bx + 1], c2 = r2[bx + 1], c3 = r3[bx + 1];
                const uint32_t h0 = lut0[a0 >> 4] | lut1[a1 >> 4] | lut2[a2 >> 4] | lut3[a3 >> 4];
                const uint32_t l0 = lut0[a0 & 15] | lut1[a1 & 15] | lut2[a2 & 15] | lut3[a3 & 15];
                const uint32_t h1 = lut0[c0 >> 4] | lut1[c1 >> 4] | lut2[c2 >> 4] | lut3[c3 >> 4];
                const uint32_t l1 = lut0[c0 & 15] | lut1[c1 & 15] | lut2[c2 & 15] | lut3[c3 & 15];
                row[0]  = pal[h0 & 0xFu];
                row[1]  = pal[(h0 >> 8) & 0xFu];
                row[2]  = pal[(h0 >> 16) & 0xFu];
                row[3]  = pal[h0 >> 24];
                row[4]  = pal[l0 & 0xFu];
                row[5]  = pal[(l0 >> 8) & 0xFu];
                row[6]  = pal[(l0 >> 16) & 0xFu];
                row[7]  = pal[l0 >> 24];
                row[8]  = pal[h1 & 0xFu];
                row[9]  = pal[(h1 >> 8) & 0xFu];
                row[10] = pal[(h1 >> 16) & 0xFu];
                row[11] = pal[h1 >> 24];
                row[12] = pal[l1 & 0xFu];
                row[13] = pal[(l1 >> 8) & 0xFu];
                row[14] = pal[(l1 >> 16) & 0xFu];
                row[15] = pal[l1 >> 24];
                row += 16;
            }
#endif
        } else {
            for (int bx = 0; bx < VgaDevice::kRowBytes; ++bx) {
                const uint16_t a = static_cast<uint16_t>(addr + bx);
                const uint8_t b0 = p0[a], b1 = p1[a], b2 = p2[a], b3 = p3[a];
                const uint32_t hi = lut0[b0 >> 4] | lut1[b1 >> 4] | lut2[b2 >> 4] | lut3[b3 >> 4];
                const uint32_t lo = lut0[b0 & 15] | lut1[b1 & 15] | lut2[b2 & 15] | lut3[b3 & 15];
                row[0] = pal[hi & 0xFu];
                row[1] = pal[(hi >> 8) & 0xFu];
                row[2] = pal[(hi >> 16) & 0xFu];
                row[3] = pal[hi >> 24];
                row[4] = pal[lo & 0xFu];
                row[5] = pal[(lo >> 8) & 0xFu];
                row[6] = pal[(lo >> 16) & 0xFu];
                row[7] = pal[lo >> 24];
                row += 8;
            }
        }
        addr = static_cast<uint16_t>(addr + VgaDevice::kRowBytes);
    }
}

void VgaDevice::export_snapshot(Snapshot& out) const {
    for (int p = 0; p < 4; ++p) {
        std::memcpy(out.planes[p], planes_[p].data(), 65536u);
    }
    std::memcpy(out.latch, latch_, sizeof(out.latch));
    out.seq_index = seq_index_;
    out.map_mask = map_mask_;
    out.gc_index = gc_index_;
    out.set_reset = set_reset_;
    out.enable_set_reset = enable_set_reset_;
    out.color_compare = color_compare_;
    out.data_rotate = data_rotate_;
    out.read_map_select = read_map_select_;
    out.gc_mode = gc_mode_;
    out.color_dont_care = color_dont_care_;
    out.bit_mask = bit_mask_;
    out.crtc_index = crtc_index_;
    std::memcpy(out.crtc_regs, crtc_regs_, sizeof(out.crtc_regs));
    out.display_start = display_start_;
    out.attr_flipflop = attr_flipflop_ ? 1u : 0u;
    out.attr_index = attr_index_;
    std::memcpy(out.attr_palette, attr_palette_, sizeof(out.attr_palette));
    out.dac_write_index = dac_write_index_;
    out.dac_write_comp = dac_write_comp_;
    out.dac_read_index = dac_read_index_;
    out.dac_read_comp = dac_read_comp_;
    std::memcpy(out.dac, dac_, sizeof(out.dac));
}

void VgaDevice::import_snapshot(const Snapshot& in) {
    for (int p = 0; p < 4; ++p) {
        std::memcpy(planes_[p].data(), in.planes[p], 65536u);
    }
    std::memcpy(latch_, in.latch, sizeof(latch_));
    seq_index_ = in.seq_index;
    map_mask_ = in.map_mask;
    gc_index_ = in.gc_index;
    set_reset_ = in.set_reset;
    enable_set_reset_ = in.enable_set_reset;
    color_compare_ = in.color_compare;
    data_rotate_ = in.data_rotate;
    read_map_select_ = in.read_map_select;
    gc_mode_ = in.gc_mode;
    color_dont_care_ = in.color_dont_care;
    bit_mask_ = in.bit_mask;
    crtc_index_ = in.crtc_index;
    std::memcpy(crtc_regs_, in.crtc_regs, sizeof(crtc_regs_));
    display_start_ = in.display_start;
    attr_flipflop_ = (in.attr_flipflop != 0);
    attr_index_ = in.attr_index;
    std::memcpy(attr_palette_, in.attr_palette, sizeof(attr_palette_));
    dac_write_index_ = in.dac_write_index;
    dac_write_comp_ = in.dac_write_comp;
    dac_read_index_ = in.dac_read_index;
    dac_read_comp_ = in.dac_read_comp;
    std::memcpy(dac_, in.dac, sizeof(dac_));
    pending_scroll_dx_ = 0;
    pending_scroll_dy_ = 0;
    pending_scroll_page_ = display_start_;
    last_scroll_ = ScrollEvent{};
    vram_dirty_ = true;
    palette_dirty_ = true;
    mark_all_rows_dirty();
    ++g_orfd_vga_write_seq;
}

} // namespace orfd::recomp
