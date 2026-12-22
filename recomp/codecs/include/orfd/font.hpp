#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace orfd {
enum class FontErrorCode { invalid_size, unsupported_code, truncated_text, limit_exceeded };
class FontError : public std::runtime_error {
public:
    FontError(FontErrorCode code, const std::string& message) : std::runtime_error(message), code_(code) {}
    FontErrorCode code() const noexcept { return code_; }
private:
    FontErrorCode code_;
};
struct MonoGlyph {
    std::uint32_t width = 0, height = 15;
    std::vector<std::uint8_t> bitmap; // Packed rows, MSB-left, ceil(width/8) bytes each.
};
// Current-release CFONT layout recovered from ORTITLE.DAT. Not Unicode and not
// an operating-system Big5 font. Original bytes select the original bitmap.
class BitmapFont {
public:
    static constexpr std::size_t resource_size = 419850;
    static BitmapFont from_bytes(std::vector<std::uint8_t> bytes);
    MonoGlyph glyph(std::uint16_t original_code) const;
    static std::size_t glyph_offset(std::uint16_t original_code);
    static std::uint16_t normalize_field_code(std::uint16_t original_code) noexcept;
    // FIELD4be2 maps out-of-range double-byte codes to its actual A140 glyph.
    // This is source-backed fallback, not a synthesized replacement bitmap;
    // supported-range out-of-file glyphs still fail strict bounds checks.
    std::vector<std::uint16_t> parse_field_text(const std::vector<std::uint8_t>& bytes) const;
    std::vector<std::uint16_t> parse_plain_text(const std::vector<std::uint8_t>& bytes) const;
private:
    explicit BitmapFont(std::vector<std::uint8_t> bytes);
    std::vector<std::uint8_t> bytes_;
};
} // namespace orfd
