#include <orfd/text.hpp>
#include <stdexcept>

namespace orfd {
void draw_original_glyph(IndexedCanvas& canvas, const MonoGlyph& glyph,
                         std::int32_t x, std::int32_t y, std::uint8_t color) {
    if ((glyph.width != 8 && glyph.width != 16) || glyph.height != 15 || glyph.bitmap.size() != glyph.width / 8 * 15 || color > 15)
        throw std::invalid_argument("invalid original glyph or foreground color");
    std::vector<std::uint8_t> foreground(60, 0);
    const auto stride = glyph.width / 8;
    for (std::size_t row = 0; row < 15; ++row)
        for (std::size_t byte = 0; byte < stride; ++byte)
            foreground[(row + 2) * 3 + byte] = glyph.bitmap[row * stride + byte];
    auto outline = foreground;
    for (std::size_t at = 6; at < 54; ++at) {
        const auto value = foreground[at];
        outline[at - 3] |= value; outline[at + 3] |= value;
        outline[at - 1] |= static_cast<std::uint8_t>(value >> 7U);
        outline[at] |= static_cast<std::uint8_t>(value << 1U);
        outline[at + 1] |= static_cast<std::uint8_t>((value & 1U) << 7U);
        outline[at] |= static_cast<std::uint8_t>(value >> 1U);
    }
    for (std::size_t at = 8; at < 54; at += 3) outline[at] &= 0xfeU;
    if (glyph.width == 8) {
        std::vector<std::uint8_t> fg(40), edge(40);
        for (std::size_t row = 0; row < 20; ++row)
            for (std::size_t byte = 0; byte < 2; ++byte) {
                fg[row * 2 + byte] = foreground[row * 3 + byte];
                edge[row * 2 + byte] = outline[row * 3 + byte];
            }
        canvas.mono(edge, 16, 20, x, y, 0); canvas.mono(fg, 16, 20, x, y, color);
    } else {
        canvas.mono(outline, 24, 20, x, y, 0); canvas.mono(foreground, 24, 20, x, y, color);
    }
}
} // namespace orfd
