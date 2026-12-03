// Keyboard translation, key repeat and scroll accumulation adapted from foot:
// input.c (MIT). Copyright (c) 2019 Daniel Eklöf.
// MIT license: third-party/foot-LICENSE.txt.
#include "platform/linux/xkb_input.hpp"

#include "platform/linux/epoll_loop.hpp"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>
#include <utf8proc.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon-compose.h>

namespace gritty::platform::wayland {
namespace {

char32_t first_codepoint(std::string_view text) {
    if (text.empty()) return 0;
    utf8proc_int32_t cp = 0;
    const auto n = utf8proc_iterate(
        reinterpret_cast<const utf8proc_uint8_t*>(text.data()),
        static_cast<utf8proc_ssize_t>(text.size()), &cp);
    return n > 0 ? static_cast<char32_t>(cp) : 0;
}

bool is_modifier_keysym(xkb_keysym_t sym) noexcept {
    switch (sym) {
        case XKB_KEY_Shift_L:
        case XKB_KEY_Shift_R:
        case XKB_KEY_Control_L:
        case XKB_KEY_Control_R:
        case XKB_KEY_Alt_L:
        case XKB_KEY_Alt_R:
        case XKB_KEY_Super_L:
        case XKB_KEY_Super_R:
        case XKB_KEY_Meta_L:
        case XKB_KEY_Meta_R:
        case XKB_KEY_Hyper_L:
        case XKB_KEY_Hyper_R:
        case XKB_KEY_Caps_Lock:
        case XKB_KEY_Num_Lock:
        case XKB_KEY_Scroll_Lock:
        case XKB_KEY_ISO_Level3_Shift:
        case XKB_KEY_ISO_Level5_Shift:
        case XKB_KEY_Mode_switch:
            return true;
        default:
            return false;
    }
}

std::optional<input::KeyCode> special_key(xkb_keysym_t sym) noexcept {
    switch (sym) {
        case XKB_KEY_Escape: return input::KeyCode::Escape;
        case XKB_KEY_Return:
        case XKB_KEY_KP_Enter: return input::KeyCode::Return;
        case XKB_KEY_Tab:
        case XKB_KEY_ISO_Left_Tab: return input::KeyCode::Tab;
        case XKB_KEY_BackSpace: return input::KeyCode::Backspace;
        case XKB_KEY_Delete: return input::KeyCode::Delete;
        case XKB_KEY_Up: return input::KeyCode::Up;
        case XKB_KEY_Down: return input::KeyCode::Down;
        case XKB_KEY_Left: return input::KeyCode::Left;
        case XKB_KEY_Right: return input::KeyCode::Right;
        case XKB_KEY_Home: return input::KeyCode::Home;
        case XKB_KEY_End: return input::KeyCode::End;
        case XKB_KEY_Page_Up: return input::KeyCode::PageUp;
        case XKB_KEY_Page_Down: return input::KeyCode::PageDown;
        case XKB_KEY_Insert: return input::KeyCode::Insert;
        case XKB_KEY_F1: return input::KeyCode::F1;
        case XKB_KEY_F2: return input::KeyCode::F2;
        case XKB_KEY_F3: return input::KeyCode::F3;
        case XKB_KEY_F4: return input::KeyCode::F4;
        case XKB_KEY_F5: return input::KeyCode::F5;
        case XKB_KEY_F6: return input::KeyCode::F6;
        case XKB_KEY_F7: return input::KeyCode::F7;
        case XKB_KEY_F8: return input::KeyCode::F8;
        case XKB_KEY_F9: return input::KeyCode::F9;
        case XKB_KEY_F10: return input::KeyCode::F10;
        case XKB_KEY_F11: return input::KeyCode::F11;
        case XKB_KEY_F12: return input::KeyCode::F12;
        default: return std::nullopt;
    }
}

} // namespace

XkbTranslator::XkbTranslator(
    xkb_context* context,
    xkb_keymap* keymap,
    xkb_state* state,
    xkb_compose_state* compose_state
) noexcept
    : keymap_(keymap),
      state_(state),
      compose_state_(compose_state) {
    (void)context;
    shift_mask_ = mod_mask(XKB_MOD_NAME_SHIFT);
    ctrl_mask_ = mod_mask(XKB_MOD_NAME_CTRL);
    alt_mask_ = mod_mask(XKB_MOD_NAME_ALT) | mod_mask("Mod1");
    meta_mask_ = mod_mask(XKB_MOD_NAME_LOGO) | mod_mask("Mod4") |
        mod_mask("Super") | mod_mask("Meta");
}

xkb_mod_mask_t XkbTranslator::mod_mask(const char* name) const noexcept {
    if (!keymap_ || !name) return 0;
    const xkb_mod_index_t index = xkb_keymap_mod_get_index(keymap_, name);
    if (index == XKB_MOD_INVALID || index >= sizeof(xkb_mod_mask_t) * 8) return 0;
    return static_cast<xkb_mod_mask_t>(1u) << index;
}

xkb_keysym_t XkbTranslator::effective_sym(uint32_t xkb_keycode) const noexcept {
    if (!state_) return XKB_KEY_NoSymbol;
    return xkb_state_key_get_one_sym(state_, xkb_keycode);
}

char32_t XkbTranslator::base_codepoint(uint32_t xkb_keycode) const noexcept {
    if (!keymap_ || !state_) return 0;
    const xkb_layout_index_t layout = xkb_state_key_get_layout(state_, xkb_keycode);
    if (layout == XKB_LAYOUT_INVALID) return 0;
    const xkb_keysym_t* syms = nullptr;
    const int count = xkb_keymap_key_get_syms_by_level(
        keymap_, xkb_keycode, layout, 0, &syms);
    if (count <= 0 || !syms) return 0;
    return xkb_keysym_to_utf32(syms[0]);
}

input::Modifiers XkbTranslator::modifiers() const noexcept {
    input::Modifiers mods;
    if (!state_) return mods;
    const xkb_mod_mask_t active =
        xkb_state_serialize_mods(state_, XKB_STATE_MODS_EFFECTIVE);
    mods.shift = (active & shift_mask_) != 0;
    mods.ctrl = (active & ctrl_mask_) != 0;
    mods.alt = (active & alt_mask_) != 0;
    mods.meta = (active & meta_mask_) != 0;
    return mods;
}

std::optional<input::KeyEvent> XkbTranslator::translate_key(
    uint32_t xkb_keycode,
    input::KeyAction action
) {
    if (!keymap_ || !state_ || xkb_keycode == 0) return std::nullopt;

    const xkb_keysym_t sym = effective_sym(xkb_keycode);
    if (sym == XKB_KEY_NoSymbol || is_modifier_keysym(sym)) return std::nullopt;

    input::KeyEvent ev;
    ev.action = action;
    ev.mods = modifiers();

    if (const auto key = special_key(sym)) ev.key = *key;
    if (sym == XKB_KEY_ISO_Left_Tab) ev.mods.shift = true;

    bool composed = false;
    if (compose_state_) {
        if (action == input::KeyAction::Press) {
            xkb_compose_state_feed(compose_state_, sym);
            const auto status = xkb_compose_state_get_status(compose_state_);
            if (status == XKB_COMPOSE_COMPOSING) return std::nullopt;
            if (status == XKB_COMPOSE_CANCELLED) {
                xkb_compose_state_reset(compose_state_);
                return std::nullopt;
            }
            if (status == XKB_COMPOSE_COMPOSED) {
                char buffer[128] = {};
                if (xkb_compose_state_get_utf8(
                        compose_state_, buffer, sizeof(buffer)) > 0) {
                    ev.text = buffer;
                    ev.codepoint = first_codepoint(ev.text);
                }
                composed = true;
                xkb_compose_state_reset(compose_state_);
            }
        } else if (action == input::KeyAction::Release &&
                   xkb_compose_state_get_status(compose_state_) ==
                       XKB_COMPOSE_COMPOSING) {
            return std::nullopt;
        }
    }

    if (!composed) {
        char buffer[64] = {};
        if (xkb_keysym_to_utf8(sym, buffer, sizeof(buffer)) > 0) {
            ev.text = buffer;
        }
        ev.codepoint = xkb_keysym_to_utf32(sym);
    }
    ev.base_codepoint = base_codepoint(xkb_keycode);

    const bool is_release = action == input::KeyAction::Release;
    if (ev.key == input::KeyCode::Unknown && ev.codepoint == 0 &&
        ev.text.empty() && !is_release) {
        return std::nullopt;
    }
    return ev;
}

bool XkbTranslator::key_repeats(uint32_t xkb_keycode) const noexcept {
    return keymap_ && xkb_keymap_key_repeats(keymap_, xkb_keycode) != 0;
}

void XkbTranslator::reset_compose() noexcept {
    if (compose_state_) xkb_compose_state_reset(compose_state_);
}

std::vector<input::MouseButton> ScrollAccumulator::add_value120(int32_t value120) {
    return add_value120_raw(value120);
}

std::vector<input::MouseButton> ScrollAccumulator::add_discrete(int32_t steps) {
    return add_value120_raw(static_cast<int64_t>(steps) * 120);
}

std::vector<input::MouseButton> ScrollAccumulator::add_continuous(double pixels) {
    if (!std::isfinite(pixels)) return {};
    pixels_ += pixels;
    const double whole = std::trunc(pixels_ / 10.0);
    if (whole == 0.0) return {};
    pixels_ -= whole * 10.0;
    return add_value120_raw(static_cast<int64_t>(whole) * 120);
}

std::vector<input::MouseButton> ScrollAccumulator::add_value120_raw(int64_t value120) {
    remainder_120_ += value120;
    return take_steps();
}

std::vector<input::MouseButton> ScrollAccumulator::take_steps() {
    std::vector<input::MouseButton> steps;
    // Bound per-event work for a malicious or confused compositor. The
    // remainder is preserved and drains on subsequent axis events.
    constexpr size_t kMaxStepsPerEvent = 64;
    while (remainder_120_ >= 120 && steps.size() < kMaxStepsPerEvent) {
        steps.push_back(input::MouseButton::WheelDown);
        remainder_120_ -= 120;
    }
    while (remainder_120_ <= -120 && steps.size() < kMaxStepsPerEvent) {
        steps.push_back(input::MouseButton::WheelUp);
        remainder_120_ += 120;
    }
    return steps;
}

void ScrollAccumulator::reset() noexcept {
    remainder_120_ = 0;
    pixels_ = 0.0;
}

XkbInput::XkbInput() {
    context_ = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!context_) return;

    std::setlocale(LC_CTYPE, "");
    const char* locale = std::setlocale(LC_CTYPE, nullptr);
    compose_table_ = xkb_compose_table_new_from_locale(
        context_, locale && *locale ? locale : "C",
        XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (compose_table_) {
        compose_state_ = xkb_compose_state_new(
            compose_table_, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

XkbInput::~XkbInput() {
    cancel_repeat();
    callback_ = {};
    clear_translator();
    if (compose_state_) {
        xkb_compose_state_unref(compose_state_);
        compose_state_ = nullptr;
    }
    if (compose_table_) {
        xkb_compose_table_unref(compose_table_);
        compose_table_ = nullptr;
    }
    if (context_) {
        xkb_context_unref(context_);
        context_ = nullptr;
    }
}

void XkbInput::clear_translator() noexcept {
    translator_.reset();
    if (state_) {
        xkb_state_unref(state_);
        state_ = nullptr;
    }
    if (keymap_) {
        xkb_keymap_unref(keymap_);
        keymap_ = nullptr;
    }
}

void XkbInput::set_keymap(int fd, uint32_t format, uint32_t size) {
    if (fd < 0) return;
    if (!context_ || format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0) {
        ::close(fd);
        return;
    }

    void* data = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) {
        ::close(fd);
        return;
    }
    xkb_keymap* new_keymap = xkb_keymap_new_from_string(
        context_, static_cast<const char*>(data),
        XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    ::munmap(data, size);
    ::close(fd);
    if (!new_keymap) return;

    xkb_state* new_state = xkb_state_new(new_keymap);
    if (!new_state) {
        xkb_keymap_unref(new_keymap);
        return;
    }

    cancel_repeat();
    // The translator holds raw xkb pointers, so destroy it before the objects.
    translator_.reset();
    if (state_) xkb_state_unref(state_);
    if (keymap_) xkb_keymap_unref(keymap_);
    keymap_ = new_keymap;
    state_ = new_state;
    translator_ = std::make_unique<XkbTranslator>(
        context_, keymap_, state_, compose_state_);
    if (compose_state_) xkb_compose_state_reset(compose_state_);
}

void XkbInput::set_modifiers(
    uint32_t depressed,
    uint32_t latched,
    uint32_t locked,
    uint32_t group
) {
    if (!state_) return;
    xkb_state_update_mask(state_, depressed, latched, locked, 0, 0, group);
}

void XkbInput::set_repeat_info(int32_t rate, int32_t delay_ms) {
    repeat_rate_ = std::max(0, rate);
    repeat_delay_ = std::max(0, delay_ms);
    if (repeat_rate_ <= 0) cancel_repeat();
}

void XkbInput::key_event(uint32_t xkb_keycode, input::KeyAction action) {
    if (!translator_) return;

    if (action == input::KeyAction::Release) {
        if (xkb_keycode == repeat_key_) cancel_repeat();
        const auto ev = translator_->translate_key(xkb_keycode, action);
        if (ev && callback_) callback_(*ev);
        return;
    }

    if (action == input::KeyAction::Press) {
        cancel_repeat();
        const auto ev = translator_->translate_key(xkb_keycode, action);
        if (ev && callback_) callback_(*ev);
        if (repeat_rate_ > 0 && translator_->key_repeats(xkb_keycode)) {
            repeat_key_ = xkb_keycode;
            schedule_repeat(repeat_delay_);
        }
        return;
    }

    // Repeat
    const auto ev = translator_->translate_key(xkb_keycode, action);
    if (ev && callback_) callback_(*ev);
}

void XkbInput::schedule_repeat(int delay_ms) {
    if (!loop_ || repeat_key_ == 0) return;
    loop_->set_scoped_timer(
        owner(), IEventLoop::TimerId::Default, std::max(1, delay_ms),
        [this] { repeat_tick(); });
}

void XkbInput::repeat_tick() {
    if (!translator_ || repeat_key_ == 0) return;
    const auto ev = translator_->translate_key(
        repeat_key_, input::KeyAction::Repeat);
    if (ev && callback_) callback_(*ev);
    if (repeat_rate_ > 0) {
        schedule_repeat(std::max(1, 1000 / repeat_rate_));
    } else {
        cancel_repeat();
    }
}

void XkbInput::cancel_repeat() {
    if (loop_) {
        loop_->cancel_scoped_timer(owner(), IEventLoop::TimerId::Default);
    }
    repeat_key_ = 0;
}

void XkbInput::reset() {
    cancel_repeat();
    if (translator_) translator_->reset_compose();
}

input::Modifiers XkbInput::modifiers() const noexcept {
    return translator_ ? translator_->modifiers() : input::Modifiers{};
}

} // namespace gritty::platform::wayland
