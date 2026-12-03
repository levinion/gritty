// zwp_text_input_v3 IME glue adapted from foot: wayland.c (MIT).
// Copyright (c) 2019 Daniel Eklöf.
// MIT license: third-party/foot-LICENSE.txt.
#include "platform/linux/wayland_ime.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "platform/linux/wayland_display.hpp"
#include "platform/linux/wayland_surface.hpp"
#include "text-input-unstable-v3-client-protocol.h"

namespace gritty::platform::wayland {

struct WaylandImeState {
    WaylandDisplay* display{nullptr};
    zwp_text_input_v3* text_input{nullptr};
    WaylandSurface* active{nullptr};
    TextInputReducer reducer;
    bool has_cursor_rect{false};
    int cursor_x{0};
    int cursor_y{0};
    int cursor_w{0};
    int cursor_h{0};

    ~WaylandImeState() {
        if (text_input) {
            zwp_text_input_v3_destroy(text_input);
            text_input = nullptr;
        }
    }

    void send_cursor_rect(
        const IWindowSurface::CursorRect& rect,
        bool force
    ) {
        if (!text_input) return;
        const int x = static_cast<int>(std::lround(rect.x));
        const int y = static_cast<int>(std::lround(rect.y));
        const int w = std::max(0, static_cast<int>(std::lround(rect.width)));
        const int h = std::max(0, static_cast<int>(std::lround(rect.height)));
        if (!force && has_cursor_rect && x == cursor_x && y == cursor_y &&
            w == cursor_w && h == cursor_h) {
            return;
        }
        has_cursor_rect = true;
        cursor_x = x;
        cursor_y = y;
        cursor_w = w;
        cursor_h = h;
        zwp_text_input_v3_set_cursor_rectangle(text_input, x, y, w, h);
        zwp_text_input_v3_commit(text_input);
        if (display) display->flush();
    }
};

namespace {

void text_input_enter(
    void* data,
    zwp_text_input_v3* text_input,
    wl_surface* surface
) {
    auto& state = *static_cast<WaylandImeState*>(data);
    WaylandSurface* target =
        state.display ? state.display->lookup_surface(surface) : nullptr;
    if (!target) return;

    if (state.active && state.active != target &&
        state.reducer.has_active_preedit()) {
        state.active->on_preedit("", 0, 0);
    }
    state.reducer.reset();
    state.active = target;
    state.has_cursor_rect = false;

    zwp_text_input_v3_enable(text_input);
    zwp_text_input_v3_set_content_type(
        text_input,
        ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
        ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_TERMINAL);
    // send_cursor_rect() commits and flushes. A second empty commit here
    // would advance the text-input serial again and trigger a redundant done.
    state.send_cursor_rect(target->cursor_rect(), true);
}

void text_input_leave(
    void* data,
    zwp_text_input_v3* text_input,
    wl_surface* surface
) {
    auto& state = *static_cast<WaylandImeState*>(data);
    WaylandSurface* leaving =
        state.display ? state.display->lookup_surface(surface) : nullptr;
    if (state.active && (!leaving || state.active == leaving)) {
        if (state.reducer.has_active_preedit()) {
            state.active->on_preedit("", 0, 0);
        }
    }
    state.reducer.reset();
    state.active = nullptr;
    state.has_cursor_rect = false;
    zwp_text_input_v3_disable(text_input);
    zwp_text_input_v3_commit(text_input);
    if (state.display) state.display->flush();
}

void text_input_preedit_string(
    void* data,
    zwp_text_input_v3*,
    const char* text,
    int32_t cursor_begin,
    int32_t cursor_end
) {
    static_cast<WaylandImeState*>(data)->reducer.on_preedit(
        text ? text : "", cursor_begin, cursor_end);
}

void text_input_commit_string(
    void* data,
    zwp_text_input_v3*,
    const char* text
) {
    static_cast<WaylandImeState*>(data)->reducer.on_commit(text ? text : "");
}

void text_input_delete_surrounding_text(
    void*,
    zwp_text_input_v3*,
    uint32_t,
    uint32_t
) {}

void text_input_done(
    void* data,
    zwp_text_input_v3*,
    uint32_t
) {
    auto& state = *static_cast<WaylandImeState*>(data);
    TextInputResult result = state.reducer.on_done();
    if (!state.active) return;
    if (!result.commit_text.empty()) {
        state.active->on_text_commit(result.commit_text);
    }
    if (result.preedit_changed) {
        state.active->on_preedit(
            result.preedit_text, result.sel_start, result.sel_end);
    }
}

const zwp_text_input_v3_listener kTextInputListener = {
    .enter = text_input_enter,
    .leave = text_input_leave,
    .preedit_string = text_input_preedit_string,
    .commit_string = text_input_commit_string,
    .delete_surrounding_text = text_input_delete_surrounding_text,
    .done = text_input_done,
#if defined(ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION)
    .action = nullptr,
#endif
#if defined(ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION)
    .language = nullptr,
#endif
#if defined(ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION)
    .preedit_hint = nullptr,
#endif
};

} // namespace

void TextInputReducer::on_preedit(
    std::string_view text,
    int32_t cursor_begin,
    int32_t cursor_end
) {
    pending_preedit_.assign(text);
    pending_cursor_begin_ = cursor_begin;
    pending_cursor_end_ = cursor_end;
    has_pending_preedit_ = true;
}

void TextInputReducer::on_commit(std::string_view text) {
    pending_commit_.append(text);
    has_pending_commit_ = true;
}

TextInputResult TextInputReducer::on_done() {
    TextInputResult result;

    if (has_pending_commit_) {
        result.commit_text = std::move(pending_commit_);
        pending_commit_.clear();
        has_pending_commit_ = false;
    }

    const bool was_active = active_preedit_nonempty_;
    if (has_pending_preedit_) {
        result.preedit_text = std::move(pending_preedit_);
        pending_preedit_.clear();
        has_pending_preedit_ = false;

        const int64_t size = static_cast<int64_t>(result.preedit_text.size());
        int64_t begin = std::clamp<int64_t>(pending_cursor_begin_, 0, size);
        int64_t end = std::clamp<int64_t>(pending_cursor_end_, 0, size);
        if (begin > end) std::swap(begin, end);
        result.sel_start = static_cast<size_t>(begin);
        result.sel_end = static_cast<size_t>(end);
        active_preedit_nonempty_ = !result.preedit_text.empty();
        result.preedit_changed = true;
    } else if (was_active) {
        // A done without a staged preedit must clear the visible preedit.
        result.preedit_text.clear();
        result.sel_start = 0;
        result.sel_end = 0;
        result.preedit_changed = true;
        active_preedit_nonempty_ = false;
    }

    return result;
}

void TextInputReducer::reset() noexcept {
    pending_preedit_.clear();
    pending_commit_.clear();
    pending_cursor_begin_ = 0;
    pending_cursor_end_ = 0;
    has_pending_preedit_ = false;
    has_pending_commit_ = false;
    active_preedit_nonempty_ = false;
}

WaylandIme::WaylandIme(WaylandDisplay& display)
    : impl_(std::make_unique<WaylandImeState>()) {
    impl_->display = &display;
    auto* manager = display.text_input_manager();
    if (!manager || !display.seat()) return;
    impl_->text_input = zwp_text_input_manager_v3_get_text_input(
        manager, display.seat());
    if (impl_->text_input) {
        zwp_text_input_v3_add_listener(
            impl_->text_input, &kTextInputListener, impl_.get());
    }
}

WaylandIme::~WaylandIme() = default;

void WaylandIme::update_cursor_rect(
    WaylandSurface& surface,
    const IWindowSurface::CursorRect& rect
) {
    if (!impl_->text_input || impl_->active != &surface) return;
    impl_->send_cursor_rect(rect, false);
}

void WaylandIme::surface_destroyed(WaylandSurface& surface) {
    if (impl_->active != &surface) return;
    impl_->active = nullptr;
    impl_->reducer.reset();
    impl_->has_cursor_rect = false;
    if (impl_->text_input) {
        zwp_text_input_v3_disable(impl_->text_input);
        zwp_text_input_v3_commit(impl_->text_input);
        if (impl_->display) impl_->display->flush();
    }
}

} // namespace gritty::platform::wayland
