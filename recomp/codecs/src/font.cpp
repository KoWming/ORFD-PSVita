#include <orfd/font.hpp>

#include <utility>

namespace orfd {
namespace {
[[noreturn]] void unsupported() { throw FontError(FontErrorCode::unsupported_code, "unsupported original CFONT character code"); }
}
BitmapFont::BitmapFont(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}
BitmapFont BitmapFont::from_bytes(std::vector<std::uint8_t> bytes) {
    if (bytes.size() != resource_size) throw FontError(FontErrorCode::invalid_size, "current CFONT profile requires exactly 419850 bytes");
    return BitmapFont(std::move(bytes));
}
std::size_t BitmapFont::glyph_offset(std::uint16_t code) {
    if (code >= 0x20 && code <= 0x7e) return 0x62e44 + static_cast<std::size_t>(code) * 15;
    const auto lead = static_cast<unsigned>(code >> 8U), trail = static_cast<unsigned>(code & 255U);
    if (!((trail >= 0x40 && trail <= 0x7e) || (trail >= 0xa1 && trail <= 0xfe))) unsupported();
    const auto column = trail <= 0x7e ? trail - 0x40 : trail - 0x62;
    std::size_t offset = 0;
    if (code >= 0xa440 && code <= 0xc67e) offset = ((lead - 0xa4) * 157U + column) * 30U;
    else if (code >= 0xc940 && code <= 0xf9fe) offset = 0x278ee + ((lead - 0xc9) * 157U + column) * 30U;
    else if (code >= 0xa140 && code <= 0xa3bf) offset = 0x5fe74 + ((lead - 0xa1) * 157U + column) * 30U;
    else if (code >= 0xc6a1 && code <= 0xc8fe) offset = 0x635e2 + ((lead - 0xc6) * 157U + column) * 30U;
    else unsupported();
    if (offset > resource_size || resource_size - offset < 30) unsupported();
    return offset;
}
MonoGlyph BitmapFont::glyph(std::uint16_t code) const {
    const auto offset = glyph_offset(code);
    const std::size_t size = code <= 0x7e ? 15 : 30;
    MonoGlyph out; out.width = code <= 0x7e ? 8 : 16;
    out.bitmap.assign(bytes_.begin() + static_cast<std::ptrdiff_t>(offset),
                      bytes_.begin() + static_cast<std::ptrdiff_t>(offset + size));
    return out;
}
std::uint16_t BitmapFont::normalize_field_code(std::uint16_t code) noexcept{
    if(code>=0x80&&!((code>=0xa140&&code<=0xa3bf)||(code>=0xa440&&code<=0xc67e)||(code>=0xc6a1&&code<=0xc8fe)||(code>=0xc940&&code<=0xf9fe)))return 0xa140;
    return code;
}
std::vector<std::uint16_t> BitmapFont::parse_field_text(const std::vector<std::uint8_t>& bytes) const {
    if(bytes.size()>4096)throw FontError(FontErrorCode::limit_exceeded,"FIELD text length limit exceeded");
    std::vector<std::uint16_t> result;
    for(std::size_t i=0;i<bytes.size();++i){
        std::uint16_t code=bytes[i];
        if(code>=0x80){
            if(i+1==bytes.size())throw FontError(FontErrorCode::truncated_text,"truncated FIELD double-byte code");
            code=static_cast<std::uint16_t>((code<<8)|bytes[++i]);
            code=normalize_field_code(code);
        }
        (void)glyph_offset(code);result.push_back(code);
    }
    return result;
}
std::vector<std::uint16_t> BitmapFont::parse_plain_text(const std::vector<std::uint8_t>& bytes) const {
    if (bytes.size() > 4096) throw FontError(FontErrorCode::limit_exceeded, "plain menu text length limit exceeded");
    std::vector<std::uint16_t> result;
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        std::uint16_t code = bytes[i];
        if (code >= 0x80) {
            if (i + 1 == bytes.size()) throw FontError(FontErrorCode::truncated_text, "truncated original double-byte character");
            const auto trail = bytes[++i];
            code = static_cast<std::uint16_t>((code << 8U) | trail);
        }
        (void)glyph_offset(code); // No replacement glyphs or silent control-token skip.
        result.push_back(code);
    }
    return result;
}
} // namespace orfd
