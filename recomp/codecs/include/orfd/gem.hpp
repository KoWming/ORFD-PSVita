#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace orfd {
// Strict profile recovered from this ORFD release, not a general GEM format.
struct GemLimits {
    std::uint32_t max_width = 2048;
    std::uint32_t max_height = 2048;
    std::uint64_t max_pixels = 4ULL * 1024 * 1024;
    std::size_t max_input_bytes = 16 * 1024 * 1024;
    std::size_t max_commands = 4 * 1024 * 1024;
};
enum class GemErrorCode {
    truncated, unsupported, invalid_header, invalid_stream, out_of_bounds,
    duplicate_position, incomplete_image, limit_exceeded
};
const char* gem_error_code_name(GemErrorCode) noexcept;
class GemError : public std::runtime_error {
public:
    GemError(GemErrorCode code, std::size_t offset, const std::string& message);
    GemErrorCode code() const noexcept { return code_; }
    std::size_t offset() const noexcept { return offset_; }
private:
    GemErrorCode code_;
    std::size_t offset_;
};
struct Rgb4 { std::uint8_t r = 0, g = 0, b = 0; };
enum class GemColorMode { dos_dac, full_range_rgb4 };
struct GemImage {
    std::uint32_t width = 0, height = 0;
    std::uint16_t transparent = 0xffff;
    std::array<Rgb4, 16> palette{};
    std::string comment; // Raw comment bytes; not assumed UTF-8.
    std::vector<std::uint8_t> indices; // Row major, 0..15, MSB-left original planes.
    std::uint32_t commands_offset = 0;
    std::size_t dictionary_offset = 0, tuple_count = 0, writes = 0, commands = 0;
    bool opaque(std::size_t pixel) const;
    // dos_dac: RGB4 -> original 6-bit DAC (n<<2) -> DOSBox bit-expanded RGB8.
    // full_range_rgb4: n*17 for explicit viewing only; not original DAC output.
    std::vector<std::uint8_t> rgb(GemColorMode mode = GemColorMode::dos_dac) const;
};
GemImage decode_gem(const std::vector<std::uint8_t>& bytes, GemLimits limits = {});
} // namespace orfd
