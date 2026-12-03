#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "platform/pal_interfaces.hpp"

namespace gritty::platform::wayland {

class WaylandDisplay;
class WaylandSurface;
struct WaylandImeState;

struct TextInputResult {
    std::string commit_text;
    std::string preedit_text;
    size_t sel_start{0};
    size_t sel_end{0};
    bool preedit_changed{false};
};

// Pure, double-buffered zwp_text_input_v3 state. preedit_string/commit_string
// only stage values; done applies them atomically. Cursor offsets are byte
// offsets and are clamped to [0, preedit.size()].
class TextInputReducer final {
public:
    void on_preedit(
        std::string_view text,
        int32_t cursor_begin,
        int32_t cursor_end);
    void on_commit(std::string_view text);
    [[nodiscard]] TextInputResult on_done();
    void reset() noexcept;

    [[nodiscard]] bool has_pending_preedit() const noexcept {
        return has_pending_preedit_;
    }
    [[nodiscard]] bool has_active_preedit() const noexcept {
        return active_preedit_nonempty_;
    }

private:
    std::string pending_preedit_;
    std::string pending_commit_;
    int32_t pending_cursor_begin_{0};
    int32_t pending_cursor_end_{0};
    bool has_pending_preedit_{false};
    bool has_pending_commit_{false};
    bool active_preedit_nonempty_{false};
};

class WaylandIme final {
public:
    explicit WaylandIme(WaylandDisplay& display);
    ~WaylandIme();

    WaylandIme(const WaylandIme&) = delete;
    WaylandIme& operator=(const WaylandIme&) = delete;

    void update_cursor_rect(
        WaylandSurface& surface,
        const IWindowSurface::CursorRect& rect);
    void surface_destroyed(WaylandSurface& surface);

private:
    std::unique_ptr<WaylandImeState> impl_;
};

} // namespace gritty::platform::wayland
