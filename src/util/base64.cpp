#include "util/base64.hpp"

#include <algorithm>
#include <array>
#include "util/xsimd_compat.hpp"

namespace gritty::util {
namespace {

constexpr int value_of(char c) noexcept {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

constexpr bool is_whitespace(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}


} // namespace

std::string encode_base64(std::string_view bytes) {
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((bytes.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 3 <= bytes.size(); i += 3) {
        const uint32_t word = (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << 16) |
            (static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 1])) << 8) |
            static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 2]));
        out.push_back(alphabet[(word >> 18) & 63]);
        out.push_back(alphabet[(word >> 12) & 63]);
        out.push_back(alphabet[(word >> 6) & 63]);
        out.push_back(alphabet[word & 63]);
    }
    if (i < bytes.size()) {
        uint32_t word = static_cast<uint32_t>(static_cast<uint8_t>(bytes[i])) << 16;
        if (i + 1 < bytes.size()) word |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[i + 1])) << 8;
        out.push_back(alphabet[(word >> 18) & 63]);
        out.push_back(alphabet[(word >> 12) & 63]);
        out.push_back(i + 1 < bytes.size() ? alphabet[(word >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

std::optional<std::vector<uint8_t>> decode_base64(
    std::string_view input,
    Base64Mode mode,
    size_t max_bytes
) {
    std::vector<uint8_t> out;
    out.reserve(std::min(max_bytes, (input.size() / 4) * 3 + 3));

    uint32_t accumulator = 0;
    int bits = 0;
    size_t i = 0;
    while (i < input.size()) {
        using B8 = xsimd::batch<uint8_t>;
        constexpr size_t N = B8::size;
        if constexpr (N >= 8) {
            if (bits == 0 && i + N <= input.size() && out.size() + (N / 4) * 3 <= max_bytes) {
                const B8 v = B8::load_unaligned(
                    reinterpret_cast<const uint8_t*>(input.data() + i));
                const auto is_upper = (v >= B8('A')) & (v <= B8('Z'));
                const auto is_lower = (v >= B8('a')) & (v <= B8('z'));
                const auto is_digit = (v >= B8('0')) & (v <= B8('9'));
                const auto is_plus = v == B8('+');
                const auto is_slash = v == B8('/');
                const auto valid = is_upper | is_lower | is_digit | is_plus | is_slash;
                if (xsimd::all(valid)) {
                    const B8 value = xsimd::select(
                        is_upper, v - B8('A'),
                        xsimd::select(
                            is_lower, v - B8('a') + B8(26),
                            xsimd::select(
                                is_digit, v - B8('0') + B8(52),
                                xsimd::select(is_plus, B8(62), B8(63)))));
                    std::array<uint8_t, N> values{};
                    value.store_unaligned(values.data());
                    for (size_t k = 0; k < N; k += 4) {
                        const uint32_t word = (static_cast<uint32_t>(values[k]) << 18) |
                            (static_cast<uint32_t>(values[k + 1]) << 12) |
                            (static_cast<uint32_t>(values[k + 2]) << 6) |
                            static_cast<uint32_t>(values[k + 3]);
                        out.push_back(static_cast<uint8_t>(word >> 16));
                        out.push_back(static_cast<uint8_t>(word >> 8));
                        out.push_back(static_cast<uint8_t>(word));
                    }
                    i += N;
                    continue;
                }
            }
        }
        const char c = input[i++];
        if (c == '=') break; // Padding: the remainder carries no data.
        const int value = value_of(c);
        if (value < 0) {
            if (mode == Base64Mode::Strict) return std::nullopt;
            if (is_whitespace(c)) continue;
            // Kitty's transmission decoder historically ignored stray bytes;
            // keep that behaviour for the relaxed mode.
            continue;
        }
        accumulator = (accumulator << 6) | static_cast<uint32_t>(value);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (out.size() >= max_bytes) return std::nullopt;
            out.push_back(static_cast<uint8_t>((accumulator >> bits) & 0xff));
        }
    }
    return out;
}

} // namespace gritty::util
