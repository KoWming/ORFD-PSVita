#pragma once
#include <orfd/canvas.hpp>
#include <orfd/font.hpp>

namespace orfd {
// Shared original 20-row scratch writer recovered in both title and ORFIELD.
// Color and glyph are validated; clipping is delegated to IndexedCanvas.
void draw_original_glyph(IndexedCanvas& canvas, const MonoGlyph& glyph,
                         std::int32_t x, std::int32_t y, std::uint8_t color = 15);
} // namespace orfd
