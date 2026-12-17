#include "core/vt_parser.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <span>
#include "util/xsimd_compat.hpp"

namespace gritty::core {
namespace {

// Returns the length of the leading printable ASCII run. xsimd supplies the
// same byte-wise range test on NEON, SSE2/SSSE3, AVX2 and scalar targets.
size_t printable_ascii_run(const uint8_t* data, size_t length) {
    using B8 = xsimd::batch<uint8_t>;
    constexpr size_t N = B8::size;
    constexpr uint8_t kFloor = 0x20;
    constexpr uint8_t kBadLimit = 0x5f;
    constexpr uint64_t msb = 0x8080808080808080ull;
    constexpr uint64_t low = 0x2020202020202020ull;
    constexpr uint64_t high = 0x7f7f7f7f7f7f7full;
    size_t i = 0;
    if constexpr (N >= 8) {
        const B8 floor(kFloor);
        const B8 bad_limit(kBadLimit);
        for (; i + 2 * N <= length; i += 2 * N) {
            const B8 v0 = B8::load_unaligned(data + i);
            const B8 v1 = B8::load_unaligned(data + i + N);
            const B8 d0 = v0 - floor;
            const B8 d1 = v1 - floor;
            if (xsimd::all(xsimd::max(d0, d1) < bad_limit)) continue;
            const auto bad0 = d0 >= bad_limit;
            const auto bad1 = d1 >= bad_limit;
            const uint64_t bits0 = bad0.mask();
            if (bits0 != 0) return i + static_cast<size_t>(std::countr_zero(bits0));
            return i + N + static_cast<size_t>(std::countr_zero(bad1.mask()));
        }
        for (; i + N <= length; i += N) {
            const B8 d = B8::load_unaligned(data + i) - floor;
            if (xsimd::all(d < bad_limit)) continue;
            return i + static_cast<size_t>(std::countr_zero((d >= bad_limit).mask()));
        }
    }
    // SWAR tail for eight bytes. This also keeps short inputs cheap.
    while (i + 8 <= length) {
        uint64_t word = 0;
        std::memcpy(&word, data + i, sizeof(word));
        const uint64_t below = (word - low) & msb;
        const uint64_t above_or_equal = msb ^ ((word - high) & msb);
        if ((below | above_or_equal | (word & msb)) != 0) break;
        i += 8;
    }
    while (i < length && data[i] >= 0x20 && data[i] <= 0x7e) ++i;
    return i;
}

// three-byte CJK ranges; everything else keeps the exact print_char() path.
bool common_wide_run_char(char32_t cp) noexcept {
    if (cp == 0x3099 || cp == 0x309a) return false;
    return (cp >= 0x4e00 && cp <= 0x9fff) ||
           (cp >= 0x3040 && cp <= 0x30ff) ||
           (cp >= 0xac00 && cp <= 0xd7af);
}

struct WideRun {
    size_t bytes{0};
    size_t count{0};
};

WideRun common_wide_run(const uint8_t* data, size_t length, char32_t* out, size_t capacity) noexcept {
    WideRun result;
    while (result.count < capacity && length - result.bytes >= 3) {
        const uint8_t* p = data + result.bytes;
        if (p[0] < 0xe0 || p[0] > 0xef ||
            (p[1] & 0xc0) != 0x80 || (p[2] & 0xc0) != 0x80) break;
        const char32_t cp = ((static_cast<char32_t>(p[0] & 0x0f) << 12) |
                             (static_cast<char32_t>(p[1] & 0x3f) << 6) |
                             static_cast<char32_t>(p[2] & 0x3f));
        if (!common_wide_run_char(cp)) break;
        out[result.count++] = cp;
        result.bytes += 3;
    }
    return result;
}

// Returns the length of a leading run consisting only of printable ASCII,
// CR, and LF. Used to fast-forward scroll overflow without touching the grid.
size_t plain_scroll_span(const uint8_t* data, size_t length) {
    using B8 = xsimd::batch<uint8_t>;
    constexpr size_t N = B8::size;
    size_t i = 0;
    if constexpr (N >= 8) {
        const B8 lo(0x20), hi(0x7e), cr('\r'), lf('\n');
        for (; i + 2 * N <= length; i += 2 * N) {
            auto allowed = [&](const B8& v) {
                return ((v >= lo) & (v <= hi)) | (v == cr) | (v == lf);
            };
            const uint8_t* p = data + i;
            auto bad0 = ~allowed(B8::load_unaligned(p));
            auto bad1 = ~allowed(B8::load_unaligned(p + N));
            if (xsimd::any(bad0 | bad1)) {
                const uint64_t bits0 = bad0.mask();
                if (bits0 != 0) return i + static_cast<size_t>(std::countr_zero(bits0));
                return i + N + static_cast<size_t>(std::countr_zero(bad1.mask()));
            }
        }
        for (; i + N <= length; i += N) {
            const B8 v = B8::load_unaligned(data + i);
            const auto bad = ~(((v >= lo) & (v <= hi)) | (v == cr) | (v == lf));
            if (xsimd::any(bad)) return i + static_cast<size_t>(std::countr_zero(bad.mask()));
        }
    }
    while (i < length) {
        const uint8_t b = data[i];
        if (!(b >= 0x20 && b <= 0x7e) && b != '\r' && b != '\n') break;
        ++i;
    }
    return i;
}

void advance_printable_state(size_t count, int& col, bool& wrap, int cols) noexcept {
    if (count == 0 || cols <= 0) return;
    if (wrap) {
        col = 0;
        wrap = false;
    }
    const int avail = cols - col;
    if (count < static_cast<size_t>(avail)) {
        col += static_cast<int>(count);
        wrap = false;
        return;
    }
    if (count == static_cast<size_t>(avail)) {
        col = cols - 1;
        wrap = true;
        return;
    }
    count -= static_cast<size_t>(avail);
    const size_t full = count / static_cast<size_t>(cols);
    const size_t rem = count % static_cast<size_t>(cols);
    if (rem == 0) {
        col = cols - 1;
        wrap = true;
    } else {
        col = static_cast<int>(rem);
        wrap = false;
    }
    (void)full;
}

struct FastScrollSkip {
    bool ok{false};
    size_t resume{0};
    int col{0};
    bool wrap{false};
};

FastScrollSkip find_fast_scroll_skip(
    const TerminalEngine& engine, const uint8_t* data, size_t length
) {
    const int rows = engine.rows();
    const int cols = engine.cols();
    const int top = engine.margin_top();
    const int bottom = engine.margin_bottom();
    const int region_rows = bottom - top + 1;
    if (rows <= 0 || cols <= 0 || region_rows <= 0) return {};
    if (length < 2048) return {};

    const size_t span_len = plain_scroll_span(data, length);
    if (span_len <= 2048) return {};
    const bool has_cr = std::memchr(data, '\r', span_len) != nullptr;
    if (!has_cr && std::memchr(data, '\n', span_len) == nullptr) return {};
    size_t run_len = 0;
    long long breaks = 0;
    long long printables_right = 0;
    size_t resume = 0;
    int new_col = 0;
    bool new_wrap = false;
    bool found = false;

    for (size_t pos = span_len; pos-- > 0;) {
        const uint8_t b = data[pos];
        if (b >= 0x20 && b <= 0x7e) {
            ++run_len;
            continue;
        }
        const long long wraps = run_len > 0
            ? static_cast<long long>((run_len - 1) / static_cast<size_t>(cols))
            : 0;
        const long long tail_breaks = breaks + wraps;
        const long long tail_printables = printables_right + static_cast<long long>(run_len);
        const size_t candidate = pos + 1;
        const bool boundary = has_cr ? (b == '\r') : (b == '\n');
        if (boundary && tail_breaks >= region_rows &&
            tail_printables > 0 && candidate >= 2048) {
            resume = candidate;
            found = true;
            break;
        }
        breaks = tail_breaks + (b == '\n' ? 1 : 0);
        printables_right = tail_printables;
        run_len = 0;
    }
    if (!found) return {};

    if (has_cr) {
        new_col = 0;
        new_wrap = false;
    } else {
        new_col = engine.cursor_col();
        new_wrap = engine.wrap_pending();
        size_t pos = 0;
        while (pos < resume) {
            const uint8_t b = data[pos];
            if (b == '\n') {
                new_wrap = false;
                ++pos;
            } else if (b == '\r') {
                new_col = 0;
                new_wrap = false;
                ++pos;
            } else {
                const size_t start = pos;
                while (pos < resume && data[pos] >= 0x20 && data[pos] <= 0x7e) ++pos;
                advance_printable_state(pos - start, new_col, new_wrap, cols);
            }
        }
    }
    return FastScrollSkip{true, resume, new_col, new_wrap};
}

// Returns the length of a payload run containing no terminal control byte.
size_t string_payload_run(const uint8_t* data, size_t length, bool osc) {
    using B8 = xsimd::batch<uint8_t>;
    constexpr size_t N = B8::size;
    size_t i = 0;
    if constexpr (N >= 8) {
        const B8 esc(0x1b), can(0x18), sub(0x1a), bel(0x07), st(0x9c);
        auto has_control = [&](const B8& v) {
            auto bad = (v == esc) | (v == can) | (v == sub) | (v == st);
            if (osc) bad = bad | (v == bel);
            return bad;
        };
        for (; i + 2 * N <= length; i += 2 * N) {
            const auto bad0 = has_control(B8::load_unaligned(data + i));
            const auto bad1 = has_control(B8::load_unaligned(data + i + N));
            if (!xsimd::any(bad0 | bad1)) continue;
            const uint64_t bits0 = bad0.mask();
            if (bits0 != 0) return i + static_cast<size_t>(std::countr_zero(bits0));
            return i + N + static_cast<size_t>(std::countr_zero(bad1.mask()));
        }
        for (; i + N <= length; i += N) {
            const auto bad = has_control(B8::load_unaligned(data + i));
            if (!xsimd::any(bad)) continue;
            return i + static_cast<size_t>(std::countr_zero(bad.mask()));
        }
    }
    while (i < length) {
        const uint8_t byte = data[i];
        if (byte == 0x1b || byte == 0x18 || byte == 0x1a || byte == 0x9c ||
            (osc && byte == 0x07)) break;
        ++i;
    }
    return i;
}

} // namespace

// State transitions follow foot vt.c (DEC's ANSI parser), with bounded strings
// for this callback-based implementation. See upstream foot vt.c and tmux source tests.
VtParser::VtParser(TerminalEngine& engine) : engine_(engine) {
    reset();
}

void VtParser::clear_sequence() noexcept {
    is_private_ = has_greater_ = has_less_ = has_equal_ = false;
    intermediate_char_ = 0;
    param_count_ = current_param_idx_ = 0;
    current_subparam_idx_ = -1;
    initialized_params_ = 0;
}

void VtParser::reset() noexcept {
    state_ = ParserState::Ground;
    clear_sequence();
    string_type_ = StringType::None;
    string_buffer_.clear();
    string_overflow_ = false;
    dcs_tmux_escape_pending_ = false;
    utf8_state_ = utf8_codepoint_ = utf8_minimum_ = 0;
    osc99_pending_.clear();
}

void VtParser::feed(std::string_view data) {
    feed(reinterpret_cast<const uint8_t*>(data.data()), data.size());
}

void VtParser::feed(const uint8_t* data, size_t length) {
    size_t i = 0;
    if (state_ == ParserState::Ground && utf8_state_ == 0 && length >= 2048 &&
        engine_.can_fast_skip_scroll()) {
        const size_t probe = std::min<size_t>(length, 64);
        if (std::memchr(data, '\n', probe) || std::memchr(data, '\r', probe)) {
            const auto skip = find_fast_scroll_skip(engine_, data, length);
            if (skip.ok) {
                engine_.apply_fast_scroll_skip(skip.col, skip.wrap);
                i = skip.resume;
            }
        }
    }
    while (i < length) {
        const bool in_string = state_ == ParserState::OscString ||
            state_ == ParserState::DcsString || state_ == ParserState::ApcString ||
            state_ == ParserState::IgnoredString;
        if (in_string && !dcs_tmux_escape_pending_ && utf8_state_ == 0) {
            const size_t start = i;
            i += string_payload_run(data + i, length - i, state_ == ParserState::OscString);
            if (i > start && state_ != ParserState::IgnoredString) {
                size_t limit = 32u * 1024u * 1024u;
                if (string_type_ == StringType::Osc) {
                    const bool is_osc52 = string_buffer_.starts_with("52;") ||
                        (string_buffer_.empty() && i - start >= 3 &&
                         data[start] == '5' && data[start + 1] == '2' && data[start + 2] == ';') ||
                        (string_buffer_ == "5" && i - start >= 2 &&
                         data[start] == '2' && data[start + 1] == ';') ||
                        (string_buffer_ == "52" && i - start >= 1 && data[start] == ';');
                    limit = is_osc52 ? (1400u * 1024u) : 65536u;
                }
                const size_t room = string_buffer_.size() < limit ? limit - string_buffer_.size() : 0;
                const size_t count = std::min(i - start, room);
                if (count) string_buffer_.append(
                    reinterpret_cast<const char*>(data + start), count);
                if (count < i - start) string_overflow_ = true;
            }
            if (i < length) process_byte(data[i++]);
            continue;
        }

        if (state_ == ParserState::Ground && utf8_state_ == 0) {
            const uint8_t b = data[i];
            if (b == '\n') {
                engine_.line_feed();
                ++i;
                continue;
            }
            if (b == '\r') {
                engine_.carriage_return();
                ++i;
                continue;
            }
            if (b >= 0x20 && b <= 0x7e) {
                if (i + 1 >= length || data[i + 1] < 0x20 || data[i + 1] > 0x7e) {
                    engine_.print_ascii_char(b);
                    ++i;
                    continue;
                }
                const size_t run = printable_ascii_run(data + i, length - i);
                if (run >= 4) {
                    engine_.print_ascii_run(std::string_view(
                        reinterpret_cast<const char*>(data + i), run));
                } else {
                    for (size_t k = 0; k < run; ++k) engine_.print_ascii_char(data[i + k]);
                }
                i += run;
                continue;
            }

            // Complete 7-bit CSI sequences are parsed in this loop instead of
            // re-entering process_byte() once per parameter byte. Any incomplete
            // or unusual sequence is left untouched for the normal state machine.
            if (b == 0x1b && i + 2 < length && data[i + 1] == '[') {
                const uint8_t first = data[i + 2];
                if (!(first >= '<' && first <= '?')) {
                    int vals[16];
                    int count = 0;
                    int cur = -1;
                    size_t k = i + 2;
                    bool handled = false;
                    while (k < length) {
                        const uint8_t byte = data[k];
                        if (byte >= '0' && byte <= '9') {
                            const int next = (cur < 0 ? 0 : cur) * 10 + (byte - '0');
                            cur = next > 65535 ? 65535 : next;
                            ++k;
                            continue;
                        }
                        if (byte == ';') {
                            if (count >= 16) break;
                            vals[count++] = cur;
                            cur = -1;
                            ++k;
                            continue;
                        }
                        if (byte < 0x40 || byte > 0x7e) break;
                        if (count >= 16) break;
                        if (count > 0 || cur >= 0) vals[count++] = cur;
                        const auto p = [&](int idx, int fallback) {
                            return idx < count && vals[idx] > 0 ? vals[idx] : fallback;
                        };
                        bool known = true;
                        switch (byte) {
                            case 'H': case 'f':
                                engine_.set_cursor_pos(p(1, 1) - 1, p(0, 1) - 1);
                                break;
                            case 'A': engine_.move_cursor_up(p(0, 1)); break;
                            case 'B': case 'e': engine_.move_cursor_down(p(0, 1)); break;
                            case 'C': case 'a': engine_.move_cursor_forward(p(0, 1)); break;
                            case 'D': engine_.move_cursor_backward(p(0, 1)); break;
                            case 'G': case '`': engine_.set_cursor_col(p(0, 1) - 1); break;
                            case 'd': engine_.set_cursor_row(p(0, 1) - 1); break;
                            case 'J': engine_.erase_in_display(p(0, 0)); break;
                            case 'K': engine_.erase_in_line(p(0, 0)); break;
                            case 'S': engine_.scroll_up(p(0, 1)); break;
                            case 'T': engine_.scroll_down(p(0, 1)); break;
                            case 'm': handle_sgr_simple(vals, count); break;
                            default: known = false; break;
                        }
                        if (!known) break;
                        state_ = ParserState::Ground;
                        i = k + 1;
                        handled = true;
                        break;
                    }
                    if (handled) continue;
                }
                clear_sequence();
                size_t j = i + 2;
                const uint8_t lead = data[j];
                if (lead >= '<' && lead <= '?') {
                    set_csi_prefix(lead);
                    ++j;
                }

                bool complete = false;
                while (j < length) {
                    const uint8_t byte = data[j];
                    if (byte >= '0' && byte <= '9') {
                        append_csi_digit(byte);
                        ++j;
                    } else if (byte == ';' || byte == ':') {
                        if (!advance_csi_param(byte)) break;
                        ++j;
                    } else if (byte >= 0x40 && byte <= 0x7e) {
                        if (!is_private_ && !has_greater_ && !has_less_ && !has_equal_) {
                            if (byte == 'H' || byte == 'f') {
                                engine_.set_cursor_pos(get_param(1, 1) - 1, get_param(0, 1) - 1);
                            } else if (byte == 'm') {
                                handle_sgr();
                            } else {
                                handle_csi(byte);
                            }
                        } else {
                            handle_csi(byte);
                        }
                        state_ = ParserState::Ground;
                        i = j + 1;
                        complete = true;
                        break;
                    } else {
                        // C0, DEL, ESC, CAN/SUB, intermediates and high bytes all
                        // need the exact normal state-machine behaviour.
                        break;
                    }
                }
                if (complete) continue;
            }

            if (b >= 0x80) {
                while (length - i >= 4 && data[i] >= 0x80) {
                    const uint8_t lead = data[i];
                    if (!engine_.grapheme_clustering() &&
                        lead >= 0xe0 && lead <= 0xef && length - i >= 12) {
                        std::array<char32_t, 128> wide{};
                        const auto run = common_wide_run(data + i, length - i, wide.data(), wide.size());
                        if (run.count >= 4) {
                            engine_.print_wide_run(std::span<const char32_t>(wide.data(), run.count));
                            i += run.bytes;
                            continue;
                        }
                    }
                    int expected = 0;
                    char32_t cp = 0;
                    uint32_t minimum = 0;
                    if (lead >= 0xc2 && lead <= 0xdf) {
                        expected = 1; cp = lead & 0x1f; minimum = 0x80;
                    } else if (lead >= 0xe0 && lead <= 0xef) {
                        expected = 2; cp = lead & 0x0f; minimum = 0x800;
                    } else if (lead >= 0xf0 && lead <= 0xf4) {
                        expected = 3; cp = lead & 0x07; minimum = 0x10000;
                    } else {
                        break;
                    }
                    bool valid = true;
                    for (int k = 1; k <= expected; ++k) {
                        if ((data[i + k] & 0xc0) != 0x80) { valid = false; break; }
                        cp = (cp << 6) | (data[i + k] & 0x3f);
                    }
                    if (!valid) break;
                    engine_.print_char(cp >= minimum && cp <= 0x10ffff &&
                        !(cp >= 0xd800 && cp <= 0xdfff) ? cp : U'\ufffd');
                    i += static_cast<size_t>(expected + 1);
                }
                if (i >= length) continue;
                if (data[i] < 0x80) continue;
            }
        }
        process_byte(data[i++]);
    }
}

void VtParser::send_response(std::string_view response) {
    if (response_cb_) response_cb_(response);
}

void VtParser::append_string(uint8_t byte) {
    // OSC stays bounded: most OSCs are short titles/links, while OSC 52 allows
    // up to ~1 MiB decoded clipboard payloads (~1.4 MiB base64). APC/DCS carry
    // Kitty image transfers and tmux passthrough up to 32 MiB.
    size_t limit = 32u * 1024u * 1024u;
    if (string_type_ == StringType::Osc) {
        const bool is_osc52 = string_buffer_.starts_with("52;") ||
            (string_buffer_ == "52" && byte == ';');
        limit = is_osc52 ? (1400u * 1024u) : 65536u;
    }
    if (string_buffer_.size() < limit) string_buffer_.push_back(static_cast<char>(byte));
    else string_overflow_ = true;
}

void VtParser::finish_string() {
    if (!string_overflow_) {
        if (state_ == ParserState::OscString) handle_osc();
        else if (state_ == ParserState::DcsString) handle_dcs();
        else if (state_ == ParserState::ApcString && apc_handler_) apc_handler_(string_buffer_);
    }
    string_buffer_.clear();
    string_type_ = StringType::None;
    string_overflow_ = false;
    dcs_tmux_escape_pending_ = false;
    // A 32 MiB image must not pin its heap capacity for the rest of the session.
    if (string_buffer_.capacity() > 256 * 1024) {
        std::string empty;
        string_buffer_.swap(empty); // Portable shrink-to-fit across libstdc++/libc++.
    }
}

void VtParser::print_codepoint(char32_t cp) {
    engine_.print_char(cp);
}

void VtParser::process_byte(uint8_t byte) {
    // CAN/SUB cancel sequences in *every* state, including strings.
    if (byte == 0x18 || byte == 0x1a) {
        reset();
        return;
    }
    if (dcs_tmux_escape_pending_ && state_ == ParserState::DcsString) {
        dcs_tmux_escape_pending_ = false;
        if (byte == 0x1b) {
            // ESC ESC inside tmux passthrough represents one literal ESC.
            append_string(0x1b);
        } else if (byte == '\\') {
            // ESC \ is the outer ST; consume it without adding it to payload.
            finish_string();
            state_ = ParserState::Ground;
        } else {
            finish_string();
            clear_sequence();
            state_ = ParserState::Escape;
            process_byte(byte);
        }
        return;
    }
    if (byte == 0x1b) {
        if (state_ == ParserState::DcsString && string_buffer_.starts_with("tmux;")) {
            dcs_tmux_escape_pending_ = true;
            return;
        }
        // ESC \ is the two-byte ST; every OSC terminated by ESC replies with ST.
        if (state_ == ParserState::OscString) osc_reply_with_st_ = true;
        finish_string();
        clear_sequence();
        utf8_state_ = 0;
        state_ = ParserState::Escape;
        return;
    }
    if (state_ == ParserState::OscString || state_ == ParserState::DcsString ||
        state_ == ParserState::ApcString || state_ == ParserState::IgnoredString) {
        // BEL terminates OSC only. DCS/APC are terminated by ST, not BEL.
        if (byte == 0x07 && state_ == ParserState::OscString) {
            osc_reply_with_st_ = false;
            finish_string();
            state_ = ParserState::Ground;
        } else if (byte == 0x9c && state_ != ParserState::IgnoredString) {
            if (state_ == ParserState::OscString) osc_reply_with_st_ = true;
            finish_string();
            state_ = ParserState::Ground;
        } else if (state_ != ParserState::IgnoredString) append_string(byte);
        return;
    }
    if (byte == 0x7f) return; // DEL is ignored, including within ESC and CSI.
    if (byte < 0x20) {
        utf8_state_ = 0;
        handle_c0(byte);
        return;
    }

    switch (state_) {
        case ParserState::Ground: {
            if (utf8_state_ && (byte & 0xc0) == 0x80) {
                utf8_codepoint_ = (utf8_codepoint_ << 6) | (byte & 0x3f);
                if (--utf8_state_ == 0) {
                    const auto cp = utf8_codepoint_;
                    print_codepoint(cp >= utf8_minimum_ && cp <= 0x10ffff &&
                        !(cp >= 0xd800 && cp <= 0xdfff) ? cp : U'\ufffd');
                }
                break;
            }
            if (utf8_state_) {
                utf8_state_ = 0;
                print_codepoint(U'\ufffd');
            }
            if (byte < 0x80) print_codepoint(byte);
            else if (byte >= 0xc2 && byte <= 0xdf) {
                utf8_codepoint_ = byte & 0x1f;
                utf8_state_ = 1;
                utf8_minimum_ = 0x80;
            } else if (byte >= 0xe0 && byte <= 0xef) {
                utf8_codepoint_ = byte & 0x0f;
                utf8_state_ = 2;
                utf8_minimum_ = 0x800;
            } else if (byte >= 0xf0 && byte <= 0xf4) {
                utf8_codepoint_ = byte & 7;
                utf8_state_ = 3;
                utf8_minimum_ = 0x10000;
            }
            break;
        }
        case ParserState::Escape:
        case ParserState::EscapeIntermediate:
            if (byte >= 0x20 && byte <= 0x2f) {
                // Only single-intermediate ESC sequences are currently supported.
                if (intermediate_char_ == 0) intermediate_char_ = byte;
                else intermediate_char_ = 0xff;
                state_ = ParserState::EscapeIntermediate;
            } else if (byte >= 0x30 && byte <= 0x7e) handle_escape(byte);
            else state_ = ParserState::Ground;
            break;
        case ParserState::CsiEntry:
        case ParserState::CsiParam:
        case ParserState::CsiIntermediate:
            parse_csi_param_byte(byte);
            break;
        case ParserState::CsiIgnore:
            if (byte >= 0x40 && byte <= 0x7e) state_ = ParserState::Ground;
            break;
        case ParserState::DcsEntry:
        case ParserState::DcsParam:
        case ParserState::DcsIntermediate:
            if (byte >= 0x40 && byte <= 0x7e) {
                append_string(byte);
                state_ = ParserState::DcsString;
            } else if (byte >= 0x20 && byte <= 0x3f) {
                append_string(byte);
            } else state_ = ParserState::DcsIgnore;
            break;
        default:
            break;
    }
}

void VtParser::handle_c0(uint8_t byte) {
    switch (byte) {
        case 0x07: if (bell_handler_) bell_handler_(); break;
        case 0x08: engine_.move_cursor_backward(1); break;
        case 0x09: engine_.tab_forward(1); break;
        case 0x0a: case 0x0b: case 0x0c: engine_.line_feed(); break;
        case 0x0d: engine_.carriage_return(); break;
        case 0x0e: engine_.select_charset(1); break;
        case 0x0f: engine_.select_charset(0); break;
        default: break;
    }
}

void VtParser::handle_escape(uint8_t byte) {
    state_ = ParserState::Ground;
    if (intermediate_char_) {
        if (intermediate_char_ >= '(' && intermediate_char_ <= '+' && (byte == '0' || byte == 'B'))
            engine_.designate_charset(intermediate_char_ - '(', byte == '0');
        return;
    }
    switch (byte) {
        case '[': clear_sequence(); state_ = ParserState::CsiEntry; break;
        case ']':
            osc_reply_with_st_ = false;
            state_ = ParserState::OscString;
            string_type_ = StringType::Osc;
            break;
        case 'P': state_ = ParserState::DcsEntry; string_type_ = StringType::Dcs; break;
        case '_': state_ = ParserState::ApcString; string_type_ = StringType::Apc; break;
        case 'X': case '^': state_ = ParserState::IgnoredString; break;
        case '7': engine_.save_cursor(); break;
        case '8': engine_.restore_cursor(); break;
        case 'M': engine_.reverse_index(); break;
        case 'D': engine_.line_feed(); break;
        case 'E': engine_.carriage_return(); engine_.line_feed(); break;
        case 'H': engine_.set_tab_stop(); break;
        case 'c':
            osc99_pending_.clear();
            engine_.reset();
            update_default_color(10, configured_fg_);
            update_default_color(11, configured_bg_);
            update_cursor_color(configured_cursor_);
            if (mouse_cursor_shape_handler_)
                mouse_cursor_shape_handler_(engine_.mouse_cursor_shape());
            if (sync_handler_) sync_handler_(false);
            break;
        default: break;
    }
}

void VtParser::parse_csi_param_byte(uint8_t byte) {
    if (state_ == ParserState::CsiEntry && byte >= '<' && byte <= '?') {
        set_csi_prefix(byte);
        state_ = ParserState::CsiParam;
        return;
    }
    if (byte >= 0x40 && byte <= 0x7e) {
        handle_csi(byte);
        state_ = ParserState::Ground;
        return;
    }
    if (byte >= 0x20 && byte <= 0x2f) {
        if (intermediate_char_) { state_ = ParserState::CsiIgnore; return; }
        intermediate_char_ = byte;
        state_ = ParserState::CsiIntermediate;
        return;
    }
    if (state_ == ParserState::CsiIntermediate) { state_ = ParserState::CsiIgnore; return; }
    state_ = ParserState::CsiParam;
    if (!consume_csi_param_byte(byte)) state_ = ParserState::CsiIgnore;
}

} // namespace gritty::core
