#include "orfd_cpu.hpp"
#include "orfd_vga.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace orfd::recomp;

int main() {
    // 1. Verify x86-16/32 flag arithmetic
    CpuState c;
    assert(op_add8(c, 0x7F, 0x01) == 0x80 && !c.cf && c.of && c.sf && !c.zf);
    assert(op_add16(c, 0xFFFF, 0x0001) == 0x0000 && c.cf && !c.of && !c.sf && c.zf);
    assert(op_sub16(c, 0x0000, 0x0001) == 0xFFFF && c.cf && !c.of && c.sf && !c.zf);
    c.cf = true;
    assert(op_adc16(c, 0xFFFF, 0x0000) == 0x0000 && c.cf && c.zf);
    c.cf = true;
    assert(op_sbb16(c, 0x0000, 0x0000) == 0xFFFF && c.cf && c.sf);
    assert(op_shl16(c, 0x8001, 1) == 0x0002 && c.cf && c.of);
    assert(op_sar16(c, 0x8000, 1) == 0xC000 && !c.cf && !c.of && c.sf);
    assert(op_rol8(c, 0x81, 1) == 0x03 && c.cf);
    assert(op_ror8(c, 0x03, 1) == 0x81 && c.cf);

    // 2. Verify 4-plane VGA Mode 12h write mode 0, write mode 1 (latch copy), DAC palette & P8 scanout
    VgaDevice vga;
    // Set DAC color 5 = RGB6(63, 32, 0)
    vga.port_out8(0x3C8, 5);
    vga.port_out8(0x3C9, 63);
    vga.port_out8(0x3C9, 32);
    vga.port_out8(0x3C9, 0);
    // Write color index 5 (planes 0 and 2) to first 8 pixels at offset 0
    vga.port_out16(0x3C4, 0x0502); // map mask = 0b0101 (planes 0 & 2)
    vga.mem_write(0, 0xFF);
    vga.port_out16(0x3C4, 0x0A02); // map mask = 0b1010 (planes 1 & 3)
    vga.mem_write(0, 0x00);

    // Latch-copy offset 0 -> offset 1 via Write Mode 1
    (void)vga.mem_read(0);
    vga.port_out16(0x3C4, 0x0F02); // all 4 planes
    vga.port_out16(0x3CE, 0x0105); // write mode 1
    vga.mem_write(1, 0x00);

    std::vector<uint8_t> idx(640u * 400u, 0);
    uint32_t pal[256]{};
    vga.render_indexed(idx.data(), 640);
    vga.fill_palette_abgr(pal);
    for (int x = 0; x < 16; ++x) assert(idx[x] == 5);
    for (int x = 16; x < 24; ++x) assert(idx[x] == 0);
    assert((pal[5] & 0xFFu) == 0xFFu);        // R
    assert(((pal[5] >> 8) & 0xFFu) == 0x82u); // G = (32<<2)|(32>>4) = 130 = 0x82
    assert(((pal[5] >> 16) & 0xFFu) == 0x00u);// B

    std::printf("PASS: cpu_vga_unit_test (flags + 4-plane VGA + P8 scanout)\n");
    return 0;
}
