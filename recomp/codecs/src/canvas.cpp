#include <orfd/canvas.hpp>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace orfd {
namespace {
void validate(const GemImage& image) {
    const auto size = static_cast<std::uint64_t>(image.width) * image.height;
    if (!image.width || !image.height || image.width > 2048 || image.height > 2048 ||
        size > 4ULL * 1024 * 1024 || size != image.indices.size())
        throw std::invalid_argument("invalid/oversized canvas image");
    if (image.transparent != 0xffff && image.transparent > 15)
        throw std::invalid_argument("invalid image transparent index");
    if (std::any_of(image.indices.begin(), image.indices.end(), [](auto i) { return i > 15; }))
        throw std::invalid_argument("invalid image pixel index");
    for (const auto c : image.palette)
        if (c.r > 15 || c.g > 15 || c.b > 15) throw std::invalid_argument("invalid RGB4 component");
}
void color_check(std::uint8_t color) {
    if (color > 15) throw std::invalid_argument("invalid draw color");
}
struct Clip { std::int64_t x0, y0, x1, y1; };
Clip clip(const GemImage& target, std::int32_t x, std::int32_t y, std::uint32_t width, std::uint32_t height) {
    return {std::max<std::int64_t>(0, x), std::max<std::int64_t>(0, y),
            std::min<std::int64_t>(target.width, static_cast<std::int64_t>(x) + width),
            std::min<std::int64_t>(target.height, static_cast<std::int64_t>(y) + height)};
}
} // namespace
IndexedCanvas::IndexedCanvas(GemImage background,PixelSink sink):image_(std::move(background)),sink_(std::move(sink)){validate(image_);}
void IndexedCanvas::put(std::size_t x,std::size_t y,std::uint8_t colour){image_.indices[y*image_.width+x]=colour;if(sink_)sink_(static_cast<unsigned>(x),static_cast<unsigned>(y),colour);}
GemImage IndexedCanvas::finish() && { return std::move(image_); }
void IndexedCanvas::fill(std::int32_t x, std::int32_t y, std::uint32_t width,
                         std::uint32_t height, std::uint8_t color) {
    color_check(color);
    const auto c = clip(image_, x, y, width, height);
    if (c.x0 >= c.x1 || c.y0 >= c.y1) return;
    for (auto row = c.y0; row < c.y1; ++row) {
        if(sink_)for(auto col=c.x0;col<c.x1;++col)sink_(static_cast<unsigned>(col),static_cast<unsigned>(row),color);
        const auto offset = static_cast<std::size_t>(row) * image_.width;
        std::fill(image_.indices.begin() + static_cast<std::ptrdiff_t>(offset + static_cast<std::size_t>(c.x0)),
                  image_.indices.begin() + static_cast<std::ptrdiff_t>(offset + static_cast<std::size_t>(c.x1)), color);
    }
}
void IndexedCanvas::checker(std::int32_t x, std::int32_t y, std::uint32_t width,
                            std::uint32_t height, std::uint8_t color) {
    color_check(color);
    const auto c = clip(image_, x, y, width, height);
    for (auto row = c.y0; row < c.y1; ++row)
        for (auto col = c.x0; col < c.x1; ++col)
            if ((row + col) % 2 == 0)
                put(static_cast<std::size_t>(col),static_cast<std::size_t>(row),color);
}
void IndexedCanvas::replace_color(std::int32_t x, std::int32_t y, std::uint32_t width,
                                  std::uint32_t height, std::uint8_t from, std::uint8_t to) {
    color_check(from); color_check(to);
    const auto c = clip(image_, x, y, width, height);
    for (auto row = c.y0; row < c.y1; ++row)
        for (auto col = c.x0; col < c.x1; ++col) {
            auto& index = image_.indices[static_cast<std::size_t>(row) * image_.width + static_cast<std::size_t>(col)];
            if (index == from) put(static_cast<std::size_t>(col),static_cast<std::size_t>(row),to);
        }
}
void IndexedCanvas::blit(const GemImage& source, PixelRect area, std::int32_t x,
                         std::int32_t y, bool transparent) {
    validate(source);
    if (area.x > source.width || area.width > source.width - area.x ||
        area.y > source.height || area.height > source.height - area.y)
        throw std::out_of_range("source blit rectangle outside image");
    if (&source == &image_) throw std::invalid_argument("aliased blit is not supported");
    const auto c = clip(image_, x, y, area.width, area.height);
    for (auto row = c.y0; row < c.y1; ++row) {
        for (auto col = c.x0; col < c.x1; ++col) {
            const auto sx = static_cast<std::size_t>(col - x) + area.x;
            const auto sy = static_cast<std::size_t>(row - y) + area.y;
            const auto index = source.indices[sy * source.width + sx];
            if (!transparent || index != source.transparent)
                put(static_cast<std::size_t>(col),static_cast<std::size_t>(row),index);
        }
    }
}
void IndexedCanvas::mono(const std::vector<std::uint8_t>& bitmap, std::uint32_t width,
                         std::uint32_t height, std::int32_t x, std::int32_t y,
                         std::uint8_t color) {
    color_check(color);
    const auto stride = (static_cast<std::uint64_t>(width) + 7) / 8;
    if (width > 2048 || height > 2048 || stride * height != bitmap.size())
        throw std::invalid_argument("invalid/oversized packed bitmap");
    const auto c = clip(image_, x, y, width, height);
    for (auto row = c.y0; row < c.y1; ++row) {
        for (auto col = c.x0; col < c.x1; ++col) {
            const auto sx = static_cast<std::size_t>(col - x), sy = static_cast<std::size_t>(row - y);
            if (bitmap[sy * static_cast<std::size_t>(stride) + sx / 8] & (0x80U >> (sx % 8)))
                put(static_cast<std::size_t>(col),static_cast<std::size_t>(row),color);
        }
    }
}
} // namespace orfd
