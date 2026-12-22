#pragma once
#include "orfd_vga.hpp"

#include <cstdint>

namespace orfd::recomp {

// Helper allowing 100% clean-room C++17 modules to draw directly into the shared
// VgaDevice (640x400 16-color 4-plane framebuffer & 6-bit DAC palette), ensuring
// seamless interop with lifted modules and Vita vita2d P8_ABGR GPU presentation.
inline void vga_write_dac_rgb4(VgaDevice& vga, const uint8_t rgb4_16x3[16][3], int fade_num = 16, int fade_den = 16) {
    vga.port_out8(0x3C8, 0);
    for (int i = 0; i < 16; ++i) {
        const uint8_t r6 = static_cast<uint8_t>(((rgb4_16x3[i][0] << 2) * fade_num) / fade_den);
        const uint8_t g6 = static_cast<uint8_t>(((rgb4_16x3[i][1] << 2) * fade_num) / fade_den);
        const uint8_t b6 = static_cast<uint8_t>(((rgb4_16x3[i][2] << 2) * fade_num) / fade_den);
        vga.port_out8(0x3C9, r6 & 0x3Fu);
        vga.port_out8(0x3C9, g6 & 0x3Fu);
        vga.port_out8(0x3C9, b6 & 0x3Fu);
    }
}

inline void vga_blit_indexed_page(VgaDevice& vga, const uint8_t* indices, int width, int height,
                                  int dst_x, int dst_y, uint16_t page_offset = 0, int transparent = -1) {
    // Write Mode 0, no rotate, no set/reset, full bit mask
    vga.port_out16(0x3CE, 0x0001); // enable set/reset = 0
    vga.port_out16(0x3CE, 0x0003); // data rotate = 0
    vga.port_out16(0x3CE, 0x0005); // write mode 0
    vga.port_out16(0x3CE, 0xFF08); // bit mask = 0xFF

    for (int y = 0; y < height; ++y) {
        const int py = dst_y + y;
        if (py < 0 || py >= VgaDevice::kHeight) continue;
        for (int bx = 0; bx < width; bx += 8) {
            const int px = dst_x + bx;
            if (px < 0 || px + 8 > VgaDevice::kWidth || (px & 7) != 0) continue;
            uint8_t plane_bytes[4]{0, 0, 0, 0};
            uint8_t mask = 0;
            for (int bit = 0; bit < 8 && (bx + bit) < width; ++bit) {
                const uint8_t idx = indices[y * width + bx + bit] & 0x0Fu;
                if (static_cast<int>(idx) == transparent) continue;
                const uint8_t bm = static_cast<uint8_t>(0x80u >> bit);
                mask |= bm;
                if (idx & 1u) plane_bytes[0] |= bm;
                if (idx & 2u) plane_bytes[1] |= bm;
                if (idx & 4u) plane_bytes[2] |= bm;
                if (idx & 8u) plane_bytes[3] |= bm;
            }
            if (mask == 0) continue;
            const uint16_t voff = static_cast<uint16_t>(page_offset + py * VgaDevice::kRowBytes + (px >> 3));
            if (mask != 0xFFu) {
                (void)vga.mem_read(voff); // load latches for transparent preservation
                vga.port_out16(0x3CE, static_cast<uint16_t>((static_cast<uint16_t>(mask) << 8) | 0x08u));
            }
            for (int p = 0; p < 4; ++p) {
                vga.port_out16(0x3C4, static_cast<uint16_t>((1u << (p + 8)) | 0x02u));
                vga.mem_write(voff, plane_bytes[p]);
            }
            if (mask != 0xFFu) {
                vga.port_out16(0x3CE, 0xFF08);
            }
        }
    }
    vga.port_out16(0x3C4, 0x0F02);
}

inline void vga_set_display_page(VgaDevice& vga, uint16_t page_offset) {
    vga.port_out16(0x3D4, static_cast<uint16_t>((page_offset & 0xFF00u) | 0x0Cu));
    vga.port_out16(0x3D4, static_cast<uint16_t>(((page_offset & 0x00FFu) << 8) | 0x0Du));
}

} // namespace orfd::recomp
