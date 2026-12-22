#include "orfd_hal.hpp"
#include "orfd_vga_blit.hpp"

#include <orfd/canvas.hpp>
#include <orfd/font.hpp>
#include <orfd/gem.hpp>
#include <orfd/text.hpp>

#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace orfd::recomp::clean_title {

namespace {

// Original Big5 menu labels (rendering uses external CFONT.FNT bitmap font)
const std::array<std::vector<uint8_t>, 4> kMainLabels{{
    {0xb6,0x7d,0xa9,0x6c,0xb9,0x43,0xc0,0xb8},                     // 開始遊戲
    {0xc4,0x7e,0xc4,0xf2,0xa4,0x57,0xa6,0xb8,0xb6,0x69,0xab,0xd7}, // 繼續上次進度
    {0xac,0x47,0xa8,0xc6,0xa4,0xb6,0xb2,0xd0},                     // 故事介紹
    {0xb5,0xb2,0xa7,0xf4,0xb9,0x43,0xc0,0xb8}                      // 結束遊戲
}};

void draw_menu_box(IndexedCanvas& canvas, const GemImage& border,
                   int x0, int y0, int cols, int rows) {
    auto tile = [&](unsigned number, int x, int y) {
        canvas.blit(border, {number % 4 * 16u, number / 4 * 20u, 16u, 20u}, x, y);
    };
    tile(0, x0, y0);
    for (int c = 1; c < cols - 1; ++c) tile(1, x0 + c * 16, y0);
    tile(2, x0 + (cols - 1) * 16, y0);
    for (int r = 0; r < rows; ++r) {
        const int y = y0 + 20 + r * 20;
        tile(4, x0, y);
        canvas.checker(x0 + 16, y, static_cast<uint32_t>((cols - 2) * 16), 20u, 8);
        tile(6, x0 + (cols - 1) * 16, y);
    }
    const int yb = y0 + 20 + rows * 20;
    tile(8, x0, yb);
    for (int c = 1; c < cols - 1; ++c) tile(9, x0 + c * 16, yb);
    tile(10, x0 + (cols - 1) * 16, yb);
}

void draw_text_line(IndexedCanvas& canvas, const BitmapFont& font,
                    const std::vector<uint8_t>& bytes, int x, int y, uint8_t color = 15) {
    int cx = x;
    for (const auto code : font.parse_plain_text(bytes)) {
        const auto glyph = font.glyph(code);
        draw_original_glyph(canvas, glyph, cx, y, color);
        cx += static_cast<int>(glyph.width);
    }
}

void present_gem_to_vga(Machine& m, const GemImage& img, int fade_step = 16) {
    uint8_t pal[16][3]{};
    for (int i = 0; i < 16; ++i) {
        pal[i][0] = img.palette[i].r;
        pal[i][1] = img.palette[i].g;
        pal[i][2] = img.palette[i].b;
    }
    vga_blit_indexed_page(m.vga, img.indices.data(), static_cast<int>(img.width),
                          static_cast<int>(img.height), 0, 0, 0, -1);
    vga_set_display_page(m.vga, 0);
    vga_write_dac_rgb4(m.vga, pal, fade_step, 16);
}

bool try_load_save_slot(Machine& m, int slot_1_to_8) {
    char fname_up[32], fname_lo[32];
    std::snprintf(fname_up, sizeof(fname_up), "APPARE%02d.SAV", slot_1_to_8);
    std::snprintf(fname_lo, sizeof(fname_lo), "appare%02d.sav", slot_1_to_8);
    auto try_open = [&](const std::string& path) -> bool {
        std::FILE* f = std::fopen(path.c_str(), "rb");
        if (!f) return false;
        std::vector<uint8_t> buf(0xBE8);
        const size_t n = std::fread(buf.data(), 1, buf.size(), f);
        std::fclose(f);
        if (n != 0xBE8) return false;
        uint8_t* st = m.shared_state();
        std::memcpy(st, buf.data(), 0xBE8);
        // Set active save slot (0-based), previous module (6=ORTITLE), next module (0=ORFIELD)
        auto w16 = [](uint8_t* p, uint16_t v) {
            p[0] = static_cast<uint8_t>(v & 0xFFu);
            p[1] = static_cast<uint8_t>(v >> 8);
        };
        w16(st + 0xBBA + 0x18, static_cast<uint16_t>(slot_1_to_8 - 1));
        w16(st + 0xBBA + 0x1A, 6u);
        w16(st + 0xBBA + 0x1C, 0u);
        return true;
    };
    if (try_open(m.save_dir + "/" + fname_up)) return true;
    if (try_open(m.save_dir + "/" + fname_lo)) return true;
    if (try_open(m.data_dir + "/" + fname_up)) return true;
    if (try_open(m.data_dir + "/" + fname_lo)) return true;
    return false;
}

void init_new_game_state(Machine& m) {
    auto r16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    };
    auto w16 = [](uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>(v >> 8);
    };
    uint8_t* st = m.shared_state();
    const uint16_t saved_slot_flag = r16(st + 0xBBA + 0x18);
    std::memset(st, 0, 0xBE8);
    // Exact New Game initial shared-state fields required by ORFIELD.DAT
    w16(st + 0x400 + 0x0546, 0x0003u);
    w16(st + 0x400 + 0x07AC, 0x0000u);
    w16(st + 0x400 + 0x07AE, 0x0000u);
    w16(st + 0x400 + 0x07B0, 0x0001u);
    w16(st + 0x400 + 0x07B2, 0x0960u);
    w16(st + 0x400 + 0x07B4, 0x0015u);
    w16(st + 0x400 + 0x07B6, 0x001Eu);
    w16(st + 0x400 + 0x07B8, 0x0001u);
    // Control block (+0xBBA)
    w16(st + 0xBBA + 0x18, saved_slot_flag);
    w16(st + 0xBBA + 0x1A, 6u); // previous module = ORTITLE
    w16(st + 0xBBA + 0x1C, 0u); // next module     = ORFIELD
    w16(st + 0xBBA + 0x1E, 1u);
}

struct SaveSlotSummary {
    bool exists = false;
    uint16_t level = 0;
    uint16_t hp = 0;
    uint16_t hp_max = 0;
    uint32_t money = 0;
    uint16_t map_id = 0;
};

SaveSlotSummary inspect_save_slot(const Machine& m, int slot_1_to_8) {
    SaveSlotSummary out{};
    char fname_up[32], fname_lo[32];
    std::snprintf(fname_up, sizeof(fname_up), "APPARE%02d.SAV", slot_1_to_8);
    std::snprintf(fname_lo, sizeof(fname_lo), "appare%02d.sav", slot_1_to_8);
    auto r16 = [](const uint8_t* p) -> uint16_t {
        return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
    };
    const std::string paths[4] = {
        m.save_dir + "/" + fname_up, m.save_dir + "/" + fname_lo,
        m.data_dir + "/" + fname_up, m.data_dir + "/" + fname_lo
    };
    for (const auto& p : paths) {
        std::FILE* f = std::fopen(p.c_str(), "rb");
        if (!f) continue;
        std::vector<uint8_t> buf(0xBE8);
        const size_t got = std::fread(buf.data(), 1, buf.size(), f);
        std::fclose(f);
        if (got == 0xBE8) {
            out.exists = true;
            // Lead character (Gento) stats at +0x400 + {0x04:LV, 0x08:MaxHP, 0x0A:HP},
            // 32-bit gold at +0xBAC (0x400+0x7AC), area/map ID at +0xBB0
            out.level  = r16(buf.data() + 0x404);
            out.hp_max = r16(buf.data() + 0x408);
            out.hp     = r16(buf.data() + 0x40A);
            out.money  = static_cast<uint32_t>(buf[0xBAC]) |
                         (static_cast<uint32_t>(buf[0xBAD]) << 8) |
                         (static_cast<uint32_t>(buf[0xBAE]) << 16) |
                         (static_cast<uint32_t>(buf[0xBAF]) << 24);
            out.map_id = r16(buf.data() + 0xBB0);
            return out;
        }
    }
    return out;
}

void write_gem_palette_only(Machine& m, const GemImage& img, int fade_step) {
    uint8_t pal[16][3]{};
    for (int i = 0; i < 16; ++i) {
        pal[i][0] = img.palette[i].r;
        pal[i][1] = img.palette[i].g;
        pal[i][2] = img.palette[i].b;
    }
    vga_write_dac_rgb4(m.vga, pal, fade_step, 16);
}

void wait_frame(Machine& m, uint16_t& out_held, uint16_t& out_edge) {
    m.poll_yield(true);
    out_held = m.phys_held_keys();
    out_edge = m.consume_clean_edges();
}

} // namespace

void entry(Machine& m) {
    std::vector<uint8_t> bg_raw, win_raw, csr_raw, fnt_raw;
    if (!m.read_or_dat_entry("ORTITLE.GEM", bg_raw) ||
        !m.read_or_dat_entry("OR_WIN01.GEM", win_raw) ||
        !m.read_or_dat_entry("CSRCHIP.GEM", csr_raw) ||
        !m.read_or_dat_entry("CFONT.FNT", fnt_raw)) {
        m.log_msg("clean_title: missing required OR.DAT title assets");
        m.set_next_module_id(7);
        return;
    }

    const GemImage bg     = decode_gem(bg_raw);
    const GemImage border = decode_gem(win_raw);
    const GemImage cursor = decode_gem(csr_raw);
    const BitmapFont font = BitmapFont::from_bytes(std::move(fnt_raw));

    // Build main menu base image
    IndexedCanvas base_canvas(bg);
    draw_menu_box(base_canvas, border, 240, 260, 10, 4);
    for (int row = 0; row < 4; ++row) {
        draw_text_line(base_canvas, font, kMainLabels[row], 288, 280 + row * 20, 15);
    }
    const GemImage main_base = std::move(base_canvas).finish();

    // Start title BGM (Track 2) & smooth 16-step palette fade-in
    m.audio.play_cd_track(2);

    auto render_main = [&](int selected, int phase, int fade) {
        IndexedCanvas c(main_base);
        const int y = 280 + selected * 20;
        const uint8_t sampled = c.image().indices[static_cast<size_t>(y) * 640u + 256u];
        c.replace_color(256, y, 128, 20, sampled, 13);
        constexpr unsigned kTiles[4] = {0, 1, 2, 1};
        c.blit(cursor, {kTiles[phase & 3] * 16u, 0u, 16u, 16u}, 256, y);
        present_gem_to_vga(m, std::move(c).finish(), fade);
    };

    auto render_load_menu = [&](int slot_idx, int phase, const SaveSlotSummary slots[8]) {
        IndexedCanvas c(bg);
        draw_menu_box(c, border, 112, 116, 26, 8);
        for (int s = 0; s < 8; ++s) {
            const int y = 136 + s * 20;
            if (s == slot_idx) {
                const uint8_t sampled = c.image().indices[static_cast<size_t>(y) * 640u + 128u];
                c.replace_color(128, y, 384, 20, sampled, 13);
            }
            const auto& info = slots[s];
            char line[96];
            if (info.exists) {
                std::snprintf(line, sizeof(line), "SAVE %02d  LV:%2u HP:%3u/%3u G:%5u M:%02u",
                              s + 1, static_cast<unsigned>(info.level),
                              static_cast<unsigned>(info.hp), static_cast<unsigned>(info.hp_max),
                              static_cast<unsigned>(info.money), static_cast<unsigned>(info.map_id));
            } else {
                std::snprintf(line, sizeof(line), "SAVE %02d  ----------------------------", s + 1);
            }
            std::vector<uint8_t> bytes(line, line + std::strlen(line));
            draw_text_line(c, font, bytes, 152, y, info.exists ? 15 : 7);
        }
        constexpr unsigned kTiles[4] = {0, 1, 2, 1};
        c.blit(cursor, {kTiles[phase & 3] * 16u, 0u, 16u, 16u}, 128, 136 + slot_idx * 20);
        present_gem_to_vga(m, std::move(c).finish(), 16);
    };

    // Upload pixels ONCE, then snappy 15-frame fade-in starting visibly from f=2 (zero cold-boot black pause!)
    render_main(0, 0, 2);
    for (int f = 2; f <= 16 && !m.quit_requested; ++f) {
        uint16_t h = 0, e = 0;
        write_gem_palette_only(m, main_base, f);
        wait_frame(m, h, e);
    }

    int selected = 0;
    int load_slot = 0;
    bool in_load_menu = false;
    SaveSlotSummary slot_info[8]{};
    int frame_cnt = 0;
    int prev_state_key = -1;

    while (!m.quit_requested && !m.cpu.halt_module) {
        const int phase = (frame_cnt / 8) & 3;
        const int state_key = (in_load_menu ? 1 : 0) * 1000 + (in_load_menu ? load_slot : selected) * 16 + phase;
        if (state_key != prev_state_key) {
            prev_state_key = state_key;
            if (in_load_menu) render_load_menu(load_slot, phase, slot_info);
            else render_main(selected, phase, 16);
        }

        uint16_t held = 0, edge = 0;
        wait_frame(m, held, edge);
        ++frame_cnt;

        if (!in_load_menu) {
            if (edge & kKeyUp)   { selected = (selected + 3) % 4; m.play_wav_index(0x1Au); }
            if (edge & kKeyDown) { selected = (selected + 1) % 4; m.play_wav_index(0x1Au); }
            if (edge & (kKeyEnter | kKeySpace | kKeyZ)) {
                m.play_wav_index(0x1Au);
                if (selected == 0) {
                    // Start New Game -> ORFIELD (0) with exact initial game state
                    init_new_game_state(m);
                    break;
                } else if (selected == 1) {
                    for (int s = 0; s < 8; ++s) slot_info[s] = inspect_save_slot(m, s + 1);
                    in_load_menu = true;
                    load_slot = 0;
                    prev_state_key = -1;
                } else if (selected == 2) {
                    // Story Intro -> OPENING (8)
                    uint8_t* st = m.shared_state();
                    st[0xBBA + 0x1A] = 6u; st[0xBBA + 0x1B] = 0u;
                    m.set_next_module_id(8);
                    break;
                } else if (selected == 3) {
                    // Exit -> 7
                    uint8_t* st = m.shared_state();
                    st[0xBBA + 0x1A] = 6u; st[0xBBA + 0x1B] = 0u;
                    m.set_next_module_id(7);
                    break;
                }
            }
        } else {
            if (edge & kKeyUp)   { load_slot = (load_slot + 7) % 8; m.play_wav_index(0x1Au); }
            if (edge & kKeyDown) { load_slot = (load_slot + 1) % 8; m.play_wav_index(0x1Au); }
            if (edge & (kKeyEsc | kKeyX)) {
                m.play_wav_index(0x15u);
                in_load_menu = false;
                prev_state_key = -1;
            } else if (edge & (kKeyEnter | kKeySpace | kKeyZ)) {
                if (try_load_save_slot(m, load_slot + 1)) {
                    m.play_wav_index(0x1Au);
                    m.set_next_module_id(0); // Enter ORFIELD with loaded save state!
                    break;
                } else {
                    m.play_wav_index(0x15u);
                }
            }
        }
    }

    // Smooth palette-only fade-out (zero pixel re-blits!)
    for (int f = 15; f >= 0 && !m.quit_requested; --f) {
        uint16_t h = 0, e = 0;
        write_gem_palette_only(m, main_base, f);
        wait_frame(m, h, e);
    }
}

ModuleDescriptor descriptor() {
    return ModuleDescriptor{6, "ORTITLE", "ORTITLE.DAT", true, &entry, nullptr};
}

} // namespace orfd::recomp::clean_title
