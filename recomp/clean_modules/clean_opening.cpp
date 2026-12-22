#include "orfd_hal.hpp"
#include "orfd_vga_blit.hpp"

#include <orfd/gem.hpp>

#include <string>
#include <vector>

namespace orfd::recomp::clean_opening {

namespace {

void write_gem_palette(Machine& m, const GemImage& img, int fade_step) {
    uint8_t pal[16][3]{};
    for (int i = 0; i < 16; ++i) {
        pal[i][0] = img.palette[i].r;
        pal[i][1] = img.palette[i].g;
        pal[i][2] = img.palette[i].b;
    }
    vga_write_dac_rgb4(m.vga, pal, fade_step, 16);
}

void present_gem(Machine& m, const GemImage& img, int fade_step) {
    const int dx = (640 - static_cast<int>(img.width)) / 2;
    const int dy = (400 - static_cast<int>(img.height)) / 2;
    vga_blit_indexed_page(m.vga, img.indices.data(), static_cast<int>(img.width),
                          static_cast<int>(img.height), dx & ~7, dy, 0, -1);
    vga_set_display_page(m.vga, 0);
    write_gem_palette(m, img, fade_step);
}

bool wait_frames(Machine& m, int count) {
    for (int i = 0; i < count && !m.quit_requested; ++i) {
        m.poll_yield(true);
        const uint16_t edge = m.consume_clean_edges();
        if (edge & (kKeyEsc | kKeyEnter | kKeySpace | kKeyX | kKeyZ)) return false;
    }
    return !m.quit_requested;
}

} // namespace

void entry(Machine& m) {
    static const char* kScenes[] = {
        "TGLLOGO.GEM",
        "OP_00A.GEM", "OP_00B.GEM",
        "OP_01A.GEM",
        "OP_02A.GEM", "OP_02B.GEM", "OP_02C.GEM",
        "OP_03A.GEM", "OP_03B.GEM", "OP_03C.GEM", "OP_03D.GEM",
        "OP_04A.GEM", "OP_04B.GEM",
        "OP_05A.GEM", "OP_05B.GEM", "OP_05C.GEM", "OP_05D.GEM", "OP_05E.GEM",
        "OP_06A.GEM", "OP_06B.GEM", "OP_06C.GEM", "OP_06D.GEM", "OP_06E.GEM", "OP_06F.GEM",
        "OP_07A.GEM", "OP_07B.GEM",
        "OP_08A.GEM", "OP_08B.GEM",
        "OP_09A.GEM", "OP_09B.GEM", "OP_09C.GEM", "OP_09D.GEM",
        "OP_09E.GEM", "OP_09F.GEM", "OP_09G.GEM", "OP_09H.GEM",
        "OP_10A.GEM", "OP_10B.GEM", "OP_10C.GEM", "OP_10D.GEM"
    };
    m.audio.play_cd_track(3); // Opening theme
    for (const char* name : kScenes) {
        std::vector<uint8_t> raw;
        if (!m.read_or_dat_entry(name, raw)) continue;
        const GemImage img = decode_gem(raw);
        m.vga.reset();
        present_gem(m, img, 0);
        for (int f = 1; f <= 16; ++f) {
            write_gem_palette(m, img, f);
            if (!wait_frames(m, 1)) goto done;
        }
        if (!wait_frames(m, 70)) goto done;
        for (int f = 15; f >= 0; --f) {
            write_gem_palette(m, img, f);
            if (!wait_frames(m, 1)) goto done;
        }
    }
done:
    m.audio.stop_cd_track();
    m.set_next_module_id(6); // Return to ORTITLE
}

ModuleDescriptor descriptor() {
    return ModuleDescriptor{8, "OPENING", "OPENING.DAT", true, &entry, nullptr};
}

} // namespace orfd::recomp::clean_opening
