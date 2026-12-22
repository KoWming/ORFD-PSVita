#include "orfd_hal.hpp"
#include "orfd_vga_blit.hpp"

#include <orfd/canvas.hpp>
#include <orfd/font.hpp>
#include <orfd/gem.hpp>
#include <orfd/text.hpp>

#include <array>
#include <string>
#include <vector>

namespace orfd::recomp::clean_ending {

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
    vga_blit_indexed_page(m.vga, img.indices.data(), static_cast<int>(img.width),
                          static_cast<int>(img.height), 0, 0, 0, -1);
    vga_set_display_page(m.vga, 0);
    write_gem_palette(m, img, fade_step);
}

bool wait_frames(Machine& m, int count) {
    for (int i = 0; i < count && !m.quit_requested; ++i) {
        m.poll_yield(true);
        const uint16_t edge = m.consume_clean_edges();
        if (edge & (kKeyEsc | kKeyEnter | kKeySpace | kKeyX | kKeyZ)) return false; // user skipped
    }
    return !m.quit_requested;
}

} // namespace

void entry(Machine& m) {
    std::vector<uint8_t> fnt_raw, txt_raw;
    if (!m.read_or_dat_entry("CFONT.FNT", fnt_raw) ||
        !m.read_or_dat_entry("ENDING.TXT", txt_raw)) {
        m.set_next_module_id(6);
        return;
    }
    const BitmapFont font = BitmapFont::from_bytes(std::move(fnt_raw));

    // Split ENDING.TXT into lines (raw Big5 bytes preserved)
    std::vector<std::vector<uint8_t>> lines;
    std::vector<uint8_t> cur;
    for (uint8_t b : txt_raw) {
        if (b == '\r') continue;
        if (b == '\n') { lines.push_back(cur); cur.clear(); }
        else cur.push_back(b);
    }
    if (!cur.empty()) lines.push_back(cur);

    // Load ending artwork: END_99A..E.GEM contain the character collages; END_00A.GEM is
    // the stone-brick border overlay (transparent index 0 in the center window).
    std::vector<uint8_t> frame_raw;
    const bool has_frame = m.read_or_dat_entry("END_00A.GEM", frame_raw);
    const GemImage border_frame = has_frame ? decode_gem(frame_raw) : GemImage{};

    static const char* kSlides[] = {"END_99A.GEM", "END_99B.GEM", "END_99C.GEM", "END_99D.GEM", "END_99E.GEM"};
    std::vector<GemImage> slides;
    for (const char* name : kSlides) {
        std::vector<uint8_t> raw;
        if (m.read_or_dat_entry(name, raw)) {
            GemImage img = decode_gem(raw);
            if (has_frame) {
                IndexedCanvas comp(img);
                comp.blit(border_frame, {0u, 0u, border_frame.width, border_frame.height}, 0, 0);
                img = std::move(comp).finish();
            }
            slides.push_back(std::move(img));
        }
    }
    if (slides.empty() && has_frame) slides.push_back(border_frame);
    if (slides.empty()) { m.set_next_module_id(6); return; }

    // Ending BGM track (Track 22, matching original CD-DA track mapping)
    m.audio.play_cd_track(22);

    // Pre-parse Big5 glyph sequences and pixel widths for clean centered rendering
    struct ParsedLine {
        std::vector<uint16_t> codes;
        int pixel_width = 0;
    };
    std::vector<ParsedLine> parsed;
    parsed.reserve(lines.size());
    for (const auto& row : lines) {
        ParsedLine pl;
        for (size_t i = 0; i < row.size(); ++i) {
            uint16_t code = row[i];
            if (code >= 0x80 && i + 1 < row.size()) {
                code = static_cast<uint16_t>((code << 8) | row[++i]);
            }
            const uint16_t norm = BitmapFont::normalize_field_code(code);
            pl.codes.push_back(norm);
            try {
                pl.pixel_width += static_cast<int>(font.glyph(norm).width);
            } catch (...) {
                pl.pixel_width += 8;
            }
        }
        parsed.push_back(std::move(pl));
    }

    // Fade in first character collage (single VRAM blit + palette-only fade!)
    present_gem(m, slides[0], 0);
    for (int f = 1; f <= 16; ++f) {
        write_gem_palette(m, slides[0], f);
        if (!wait_frames(m, 2)) { m.set_next_module_id(6); return; }
    }

    // Smooth vertical centered credit roll over ending character collages
    const int total_scroll = static_cast<int>(parsed.size()) * 20 + 400;
    for (int scroll = 0; scroll < total_scroll && !m.quit_requested; scroll += 1) {
        const size_t slide_idx = std::min(slides.size() - 1,
            static_cast<size_t>((scroll * static_cast<int>(slides.size())) / std::max(1, total_scroll)));
        IndexedCanvas canvas(slides[slide_idx]);
        const int first_line = std::max(0, (scroll - 400) / 20);
        const int last_line = std::min<int>(static_cast<int>(parsed.size()), scroll / 20 + 2);
        for (int li = first_line; li < last_line; ++li) {
            const int y = 400 + li * 20 - scroll;
            if (y <= -20 || y >= 400) continue;
            int x = std::max(16, (640 - parsed[li].pixel_width) / 2);
            for (uint16_t norm : parsed[li].codes) {
                try {
                    const auto g = font.glyph(norm);
                    draw_original_glyph(canvas, g, x + 1, y + 1, 0);
                    draw_original_glyph(canvas, g, x, y, 15);
                    x += static_cast<int>(g.width);
                } catch (...) {
                    x += 8;
                }
            }
        }
        present_gem(m, std::move(canvas).finish(), 16);
        if (!wait_frames(m, 1)) break;
    }

    // Fade out & return to ORTITLE (6) (single VRAM blit + palette-only fade!)
    present_gem(m, slides.back(), 15);
    for (int f = 15; f >= 0; --f) {
        write_gem_palette(m, slides.back(), f);
        if (!wait_frames(m, 2)) break;
    }
    m.audio.stop_cd_track();
    m.set_next_module_id(6);
}

ModuleDescriptor descriptor() {
    return ModuleDescriptor{9, "ENDING", "ENDING.DAT", true, &entry, nullptr};
}

} // namespace orfd::recomp::clean_ending
