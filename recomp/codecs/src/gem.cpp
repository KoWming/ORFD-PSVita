#include <orfd/gem.hpp>

#include <algorithm>
#include <limits>

namespace orfd {
namespace {
[[noreturn]] void bad(GemErrorCode code, std::size_t offset, const std::string& what) {
    throw GemError(code, offset, what);
}
std::uint16_t le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(static_cast<unsigned>(p[0]) | (static_cast<unsigned>(p[1]) << 8U));
}
std::uint32_t le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(le16(p)) | (static_cast<std::uint32_t>(le16(p + 2)) << 16U);
}
} // namespace
const char* gem_error_code_name(GemErrorCode code) noexcept {
    switch (code) {
    case GemErrorCode::truncated: return "truncated";
    case GemErrorCode::unsupported: return "unsupported";
    case GemErrorCode::invalid_header: return "invalid_header";
    case GemErrorCode::invalid_stream: return "invalid_stream";
    case GemErrorCode::out_of_bounds: return "out_of_bounds";
    case GemErrorCode::duplicate_position: return "duplicate_position";
    case GemErrorCode::incomplete_image: return "incomplete_image";
    case GemErrorCode::limit_exceeded: return "limit_exceeded";
    }
    return "unknown";
}
GemError::GemError(GemErrorCode c, std::size_t p, const std::string& s)
    : std::runtime_error(s), code_(c), offset_(p) {}
bool GemImage::opaque(std::size_t pixel) const {
    return indices.at(pixel) != transparent;
}
std::vector<std::uint8_t> GemImage::rgb(GemColorMode mode) const {
    if (indices.size() > std::numeric_limits<std::size_t>::max() / 3)
        bad(GemErrorCode::limit_exceeded, 0, "RGB conversion overflows size_t");
    std::vector<std::uint8_t> out;
    out.reserve(indices.size() * 3);
    auto channel = [mode](std::uint8_t n) {
        if (mode == GemColorMode::full_range_rgb4) return static_cast<std::uint8_t>(n * 17U);
        const auto dac = static_cast<unsigned>(n) << 2U;
        return static_cast<std::uint8_t>((dac << 2U) | (dac >> 4U));
    };
    for (const auto index : indices) {
        const auto& color = palette.at(index);
        out.push_back(channel(color.r)); out.push_back(channel(color.g)); out.push_back(channel(color.b));
    }
    return out;
}
GemImage decode_gem(const std::vector<std::uint8_t>& bytes, GemLimits limits) {
    if (bytes.size() > limits.max_input_bytes) bad(GemErrorCode::limit_exceeded, 0, "GEM input limit exceeded");
    if (bytes.size() < 41) bad(GemErrorCode::truncated, bytes.size(), "GEM header/comment is truncated");
    if (bytes[0] != 'G' || bytes[1] != 'e' || bytes[2] != 'm' || bytes[3] != 2 || bytes[4] != 4 || bytes[5] != 0)
        bad(GemErrorCode::unsupported, 0, "expected ORFD Gem v2, four planes, mode zero");
    GemImage image;
    image.transparent = le16(bytes.data() + 6);
    if (image.transparent != 0xffff && image.transparent > 15)
        bad(GemErrorCode::unsupported, 6, "unsupported transparency value");
    const auto stride = le16(bytes.data() + 8);
    image.width = static_cast<std::uint32_t>(stride) * 8U;
    image.height = le16(bytes.data() + 10);
    const auto slots64 = static_cast<std::uint64_t>(stride) * image.height;
    if (!stride || !image.height) bad(GemErrorCode::invalid_header, 8, "zero image dimensions");
    if (image.width > limits.max_width || image.height > limits.max_height ||
        slots64 * 8 > limits.max_pixels || slots64 * 8 > std::numeric_limits<std::size_t>::max())
        bad(GemErrorCode::limit_exceeded, 8, "decoded dimensions exceed limits");
    const auto slots = static_cast<std::size_t>(slots64);
    image.commands_offset = le32(bytes.data() + 12);
    if (image.commands_offset < 41 || image.commands_offset >= bytes.size())
        bad(GemErrorCode::invalid_header, 12, "command stream outside resource");
    const auto end = bytes.begin() + image.commands_offset;
    const auto comment_end = std::find(bytes.begin() + 40, end, 0);
    if (comment_end == end) bad(GemErrorCode::invalid_header, 40, "unterminated comment before dictionary");
    image.dictionary_offset = static_cast<std::size_t>(comment_end - bytes.begin()) + 1;
    if (image.commands_offset - image.dictionary_offset < 4 ||
        (image.commands_offset - image.dictionary_offset) % 4 != 0)
        bad(GemErrorCode::invalid_header, image.dictionary_offset, "dictionary is empty or not tuple aligned");
    image.comment.assign(bytes.begin() + 40, comment_end);
    for (std::size_t pair = 0; pair < 8; ++pair) {
        const auto a = bytes[16 + pair * 3], b = bytes[17 + pair * 3], c = bytes[18 + pair * 3];
        image.palette[pair * 2] = {static_cast<std::uint8_t>(a & 15U), static_cast<std::uint8_t>(b >> 4U), static_cast<std::uint8_t>(a >> 4U)};
        image.palette[pair * 2 + 1] = {static_cast<std::uint8_t>(c >> 4U), static_cast<std::uint8_t>(c & 15U), static_cast<std::uint8_t>(b & 15U)};
    }
    image.indices.resize(slots * 8);
    std::vector<std::uint8_t> written(slots, 0);
    std::array<std::uint8_t, 4> tuple{};
    std::size_t dictionary = image.dictionary_offset, cp = image.commands_offset;
    std::size_t pos = 0, anchor = 0;
    bool anchor_valid = true;
    auto get_tuple = [&] {
        if (dictionary > image.commands_offset || image.commands_offset - dictionary < 4)
            bad(GemErrorCode::invalid_stream, dictionary, "dictionary exhausted");
        std::copy_n(bytes.data() + dictionary, 4, tuple.begin());
        dictionary += 4; ++image.tuple_count;
    };
    auto emit = [&] {
        if (pos >= slots) bad(GemErrorCode::out_of_bounds, cp, "pixel-byte position outside image");
        // Stream position traverses each byte column top-to-bottom, then right.
        const auto x = pos / image.height, y = pos % image.height;
        const auto cell = y * stride + x;
        if (written[cell]) bad(GemErrorCode::duplicate_position, cp, "pixel-byte position written twice");
        written[cell] = 1; ++image.writes;
        for (unsigned bit = 0; bit < 8; ++bit) {
            unsigned index = 0;
            for (unsigned plane = 0; plane < 4; ++plane)
                index |= ((tuple[plane] >> (7U - bit)) & 1U) << plane;
            image.indices[cell * 8 + bit] = static_cast<std::uint8_t>(index);
        }
    };
    auto advance = [&](std::size_t count) {
        if (pos >= slots || count >= slots - pos)
            bad(GemErrorCode::out_of_bounds, cp, "advance beyond image");
        pos += count;
        if (!anchor_valid) { anchor = pos; anchor_valid = true; }
    };
    auto byte = [&]() {
        if (cp >= bytes.size()) bad(GemErrorCode::truncated, cp, "truncated command stream");
        return bytes[cp++];
    };
    auto next_record = [&]() {
        get_tuple(); pos = anchor; anchor_valid = false;
    };
    get_tuple(); emit();
    bool finished = false;
    while (!finished) {
        if (image.commands >= limits.max_commands)
            bad(GemErrorCode::limit_exceeded, cp, "command budget exceeded");
        ++image.commands;
        const auto command = byte();
        if (command == 0) {
            if (cp >= bytes.size()) bad(GemErrorCode::truncated, cp, "truncated record/end marker");
            if (bytes[cp] == 0) { ++cp; finished = true; }
            else next_record();
            continue;
        }
        unsigned flag = 0x80;
        while (!(command & flag)) flag >>= 1U;
        if (flag < 8) bad(GemErrorCode::unsupported, cp - 1, "unobserved command flag");
        std::size_t count = command & (flag - 1U);
        if (!count) {
            const auto high = byte(); const auto low = byte();
            count = (static_cast<std::size_t>(high) << 8U) | low;
        } else if (count & (flag >> 1U)) {
            count = ((count ^ (flag >> 1U)) << 8U) | byte();
        }
        if (!count) bad(GemErrorCode::invalid_stream, cp, "zero count would wrap DOS LOOP");
        if (flag == 0x80) { advance(count); emit(); }
        else if (flag == 0x40 || flag == 0x20 || flag == 0x10) {
            const std::size_t step = flag == 0x40 ? 1 : flag == 0x20 ? 2 : 4;
            // A valid image cannot contain more emissions than slots.
            if (count > slots - image.writes) bad(GemErrorCode::invalid_stream, cp, "run emits too many cells");
            for (std::size_t i = 0; i < count; ++i) { advance(step); emit(); }
        } else {
            if (count > slots - image.writes) bad(GemErrorCode::invalid_stream, cp, "inline emits too many cells");
            for (std::size_t i = 0; i < count; ++i) {
                if (i) get_tuple();
                advance(1); emit(); anchor_valid = false;
            }
            if (cp >= bytes.size()) bad(GemErrorCode::truncated, cp, "truncated inline end marker");
            if (bytes[cp] == 0) { ++cp; finished = true; }
            else next_record();
        }
    }
    if (dictionary != image.commands_offset || cp != bytes.size())
        bad(GemErrorCode::invalid_stream, cp, "unused dictionary or trailing command bytes");
    if (image.writes != slots)
        bad(GemErrorCode::incomplete_image, cp, "image has unwritten cells");
    return image;
}
} // namespace orfd
