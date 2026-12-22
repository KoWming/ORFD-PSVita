#pragma once

#include <orfd/gem.hpp>
#include <functional>

namespace orfd {
struct PixelRect { std::uint32_t x = 0, y = 0, width = 0, height = 0; };
// CPU reference compositor. All coordinates are logical pixels, not VGA bytes.
// Source palette is intentionally ignored: blits copy indices into the retained
// destination palette, matching the original menu's shared VGA palette.
class IndexedCanvas {
public:
    using PixelSink=std::function<void(unsigned,unsigned,std::uint8_t)>;
    explicit IndexedCanvas(GemImage background,PixelSink sink={});
    const GemImage& image() const noexcept { return image_; }
    GemImage finish() &&;
    void fill(std::int32_t x, std::int32_t y, std::uint32_t width,
              std::uint32_t height, std::uint8_t color);
    void checker(std::int32_t x, std::int32_t y, std::uint32_t width,
                 std::uint32_t height, std::uint8_t color);
    void replace_color(std::int32_t x, std::int32_t y, std::uint32_t width,
                       std::uint32_t height, std::uint8_t from, std::uint8_t to);
    void blit(const GemImage& source, PixelRect area, std::int32_t x,
              std::int32_t y, bool transparent = true);
    // Packed 1bpp bitmap, row major, MSB-left; no glyph extraction/encoding here.
    // Only set bits are drawn; clear bits preserve the existing background.
    void mono(const std::vector<std::uint8_t>& bitmap, std::uint32_t width,
              std::uint32_t height, std::int32_t x, std::int32_t y,
              std::uint8_t color);
private:
    GemImage image_;
    PixelSink sink_;
    void put(std::size_t x,std::size_t y,std::uint8_t colour);
};
} // namespace orfd
