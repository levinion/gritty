#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <xkbcommon/xkbcommon.h>

#include "input/input_events.hpp"

struct xkb_compose_table;
struct xkb_compose_state;

namespace gritty::platform::wayland {

class EpollRunLoop;

// Pure xkbcommon translation, independent of Wayland. The caller owns the xkb
// objects; modifier state is fed through wl_keyboard.modifiers, exactly like
// foot/input.c (xkb_state_update_mask in the modifiers event).
class XkbTranslator final {
public:
    XkbTranslator(
        xkb_context* context,
        xkb_keymap* keymap,
        xkb_state* state,
        xkb_compose_state* compose_state = nullptr
    ) noexcept;

    std::optional<input::KeyEvent> translate_key(
        uint32_t xkb_keycode,
        input::KeyAction action);

    [[nodiscard]] bool key_repeats(uint32_t xkb_keycode) const noexcept;
    [[nodiscard]] input::Modifiers modifiers() const noexcept;
    void reset_compose() noexcept;

private:
    [[nodiscard]] xkb_keysym_t effective_sym(uint32_t xkb_keycode) const noexcept;
    [[nodiscard]] char32_t base_codepoint(uint32_t xkb_keycode) const noexcept;
    [[nodiscard]] xkb_mod_mask_t mod_mask(const char* name) const noexcept;

    xkb_context* context_{nullptr};
    xkb_keymap* keymap_{nullptr};
    xkb_state* state_{nullptr};
    xkb_compose_state* compose_state_{nullptr};
    xkb_mod_mask_t shift_mask_{0};
    xkb_mod_mask_t ctrl_mask_{0};
    xkb_mod_mask_t alt_mask_{0};
    xkb_mod_mask_t meta_mask_{0};
};

// Turns axis_value120/axis_discrete/axis events into discrete wheel clicks.
// `axis` pixels are only a fallback (10 px == 120) when the compositor does not
// provide axis_value120 or axis_discrete.
class ScrollAccumulator final {
public:
    std::vector<input::MouseButton> add_value120(int32_t value120);
    std::vector<input::MouseButton> add_discrete(int32_t steps);
    std::vector<input::MouseButton> add_continuous(double pixels);

    [[nodiscard]] int64_t value120_remainder() const noexcept {
        return remainder_120_;
    }
    [[nodiscard]] double pixel_remainder() const noexcept { return pixels_; }
    void reset() noexcept;

private:
    std::vector<input::MouseButton> add_value120_raw(int64_t value120);
    std::vector<input::MouseButton> take_steps();

    int64_t remainder_120_{0};
    double pixels_{0.0};
};

// Wayland keyboard glue: keymap/repeat timer + compose state. Key events are
// forwarded to the currently focused surface by WaylandDisplay.
class XkbInput final {
public:
    using KeyCallback = std::function<void(const input::KeyEvent&)>;

    XkbInput();
    ~XkbInput();

    XkbInput(const XkbInput&) = delete;
    XkbInput& operator=(const XkbInput&) = delete;

    void set_loop(EpollRunLoop& loop) noexcept { loop_ = &loop; }
    void clear_loop() noexcept {
        cancel_repeat();
        loop_ = nullptr;
    }
    void set_key_callback(KeyCallback callback) { callback_ = std::move(callback); }

    // Takes ownership of fd, like wl_keyboard.keymap requires.
    void set_keymap(int fd, uint32_t format, uint32_t size);
    void set_modifiers(
        uint32_t depressed,
        uint32_t latched,
        uint32_t locked,
        uint32_t group);
    void set_repeat_info(int32_t rate, int32_t delay_ms);

    void key_event(uint32_t xkb_keycode, input::KeyAction action);
    void cancel_repeat();
    void reset();

    [[nodiscard]] input::Modifiers modifiers() const noexcept;
    [[nodiscard]] ScrollAccumulator& scroll() noexcept { return scroll_; }
    [[nodiscard]] bool has_keymap() const noexcept { return translator_ != nullptr; }

private:
    [[nodiscard]] uintptr_t owner() const noexcept {
        return reinterpret_cast<uintptr_t>(this);
    }

    void schedule_repeat(int delay_ms);
    void repeat_tick();
    void clear_translator() noexcept;

    xkb_context* context_{nullptr};
    xkb_keymap* keymap_{nullptr};
    xkb_state* state_{nullptr};
    xkb_compose_table* compose_table_{nullptr};
    xkb_compose_state* compose_state_{nullptr};
    std::unique_ptr<XkbTranslator> translator_;
    EpollRunLoop* loop_{nullptr};
    KeyCallback callback_;
    ScrollAccumulator scroll_;

    int32_t repeat_rate_{25};
    int32_t repeat_delay_{600};
    uint32_t repeat_key_{0};
};

} // namespace gritty::platform::wayland
