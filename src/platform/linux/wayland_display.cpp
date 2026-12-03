// Wayland connection/registry/seat management adapted from foot:
// wayland.c (MIT). Copyright (c) 2019 Daniel Eklöf.
// MIT license: third-party/foot-LICENSE.txt.
#include "platform/linux/wayland_display.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#include <wayland-cursor.h>

#include "platform/linux/epoll_loop.hpp"
#include "platform/linux/wayland_ime.hpp"
#include "platform/linux/wayland_surface.hpp"
#include "platform/linux/wl_clipboard.hpp"
#include "platform/linux/xkb_input.hpp"

#include "cursor-shape-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "primary-selection-unstable-v1-client-protocol.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

namespace gritty::platform::wayland {
namespace {

constexpr uint32_t kMouseButtonLeft = 0x110;
constexpr uint32_t kMouseButtonRight = 0x111;
constexpr uint32_t kMouseButtonMiddle = 0x112;

const char* cursor_theme_name(MouseCursorShape shape) noexcept {
    switch (shape) {
        case MouseCursorShape::Default: return "default";
        case MouseCursorShape::Text: return "text";
        case MouseCursorShape::Pointer: return "pointer";
        case MouseCursorShape::EwResize: return "ew-resize";
        case MouseCursorShape::NsResize: return "ns-resize";
        case MouseCursorShape::NeswResize: return "nesw-resize";
        case MouseCursorShape::NwseResize: return "nwse-resize";
        case MouseCursorShape::Crosshair: return "crosshair";
        case MouseCursorShape::Move: return "move";
        case MouseCursorShape::NotAllowed: return "not-allowed";
        case MouseCursorShape::Hidden: return nullptr;
    }
    return "default";
}

uint32_t cursor_protocol_shape(MouseCursorShape shape) noexcept {
    switch (shape) {
        case MouseCursorShape::Default:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
        case MouseCursorShape::Text:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT;
        case MouseCursorShape::Pointer:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER;
        case MouseCursorShape::EwResize:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE;
        case MouseCursorShape::NsResize:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE;
        case MouseCursorShape::NeswResize:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE;
        case MouseCursorShape::NwseResize:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE;
        case MouseCursorShape::Crosshair:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_CROSSHAIR;
        case MouseCursorShape::Move:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_MOVE;
        case MouseCursorShape::NotAllowed:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NOT_ALLOWED;
        case MouseCursorShape::Hidden:
            return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
    }
    return WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT;
}

input::MouseButton mouse_button_from_linux(uint32_t button) noexcept {
    switch (button) {
        case kMouseButtonLeft: return input::MouseButton::Left;
        case kMouseButtonRight: return input::MouseButton::Right;
        case kMouseButtonMiddle: return input::MouseButton::Middle;
        default: return input::MouseButton::None;
    }
}

} // namespace

struct WaylandDisplayState {
    wl_display* display{nullptr};
    wl_registry* registry{nullptr};
    wl_compositor* compositor{nullptr};
    wl_shm* shm{nullptr};
    xdg_wm_base* wm_base{nullptr};
    wl_seat* seat{nullptr};
    wp_viewporter* viewporter{nullptr};
    wp_fractional_scale_manager_v1* fractional_scale_manager{nullptr};
    zxdg_decoration_manager_v1* decoration_manager{nullptr};
    wp_cursor_shape_manager_v1* cursor_shape_manager{nullptr};
    wl_data_device_manager* data_device_manager{nullptr};
    zwp_primary_selection_device_manager_v1* primary_selection_manager{nullptr};
    zwp_text_input_manager_v3* text_input_manager{nullptr};
    xdg_activation_v1* activation{nullptr};

    wl_keyboard* keyboard{nullptr};
    wl_pointer* pointer{nullptr};
    wp_cursor_shape_device_v1* cursor_shape_device{nullptr};
    wl_cursor_theme* cursor_theme{nullptr};
    wl_surface* cursor_surface{nullptr};
    int cursor_theme_scale{0};

    struct OutputInfo {
        wl_output* output{nullptr};
        uint32_t name{0};
        int32_t scale{1};
    };
    std::vector<OutputInfo> outputs;
    std::unordered_map<wl_surface*, WaylandSurface*> surfaces;
    WaylandSurface* keyboard_focus{nullptr};
    WaylandSurface* pointer_focus{nullptr};

    XkbInput xkb;
    std::unique_ptr<WaylandClipboard> clipboard;
    std::unique_ptr<WaylandIme> ime;
    EpollRunLoop* loop{nullptr};
    int fd{-1};
    bool want_write{false};
    bool disconnected{false};
    uint32_t last_serial{0};
    uint32_t pointer_enter_serial{0};
    double pointer_x{0.0};
    double pointer_y{0.0};
    input::MouseButton pointer_button{input::MouseButton::None};
    bool axis_has_value120{false};
    bool axis_has_discrete{false};
    std::function<void()> disconnect_cb;

    ~WaylandDisplayState();

    void handle_fd(uint32_t events);
    void flush();
    void disconnect();
    void apply_cursor(MouseCursorShape shape);
    bool ensure_cursor_theme(double scale);
    [[nodiscard]] int find_output_scale(wl_output* output) const noexcept;
    void notify_output_scale(wl_output* output, int32_t scale);
    void destroy_keyboard() noexcept;
    void destroy_pointer() noexcept;
    void destroy_cursor_shape_device() noexcept;
};

WaylandDisplayState::~WaylandDisplayState() {
    // These own data devices/text input created from the seat and managers.
    ime.reset();
    clipboard.reset();
    if (cursor_shape_device) wp_cursor_shape_device_v1_destroy(cursor_shape_device);
    if (pointer) wl_pointer_destroy(pointer);
    if (keyboard) wl_keyboard_destroy(keyboard);
    if (cursor_surface) wl_surface_destroy(cursor_surface);
    if (cursor_theme) wl_cursor_theme_destroy(cursor_theme);
    if (seat) wl_seat_destroy(seat);
    for (const auto& output : outputs) {
        if (output.output) wl_output_destroy(output.output);
    }
    if (activation) xdg_activation_v1_destroy(activation);
    if (text_input_manager) zwp_text_input_manager_v3_destroy(text_input_manager);
    if (primary_selection_manager) {
        zwp_primary_selection_device_manager_v1_destroy(primary_selection_manager);
    }
    if (data_device_manager) wl_data_device_manager_destroy(data_device_manager);
    if (cursor_shape_manager) wp_cursor_shape_manager_v1_destroy(cursor_shape_manager);
    if (decoration_manager) zxdg_decoration_manager_v1_destroy(decoration_manager);
    if (fractional_scale_manager) {
        wp_fractional_scale_manager_v1_destroy(fractional_scale_manager);
    }
    if (viewporter) wp_viewporter_destroy(viewporter);
    if (wm_base) xdg_wm_base_destroy(wm_base);
    if (shm) wl_shm_destroy(shm);
    if (compositor) wl_compositor_destroy(compositor);
    if (registry) wl_registry_destroy(registry);
    if (display) wl_display_disconnect(display);
}

void WaylandDisplayState::destroy_keyboard() noexcept {
    if (!keyboard) return;
    wl_keyboard_destroy(keyboard);
    keyboard = nullptr;
    keyboard_focus = nullptr;
}

void WaylandDisplayState::destroy_pointer() noexcept {
    destroy_cursor_shape_device();
    if (pointer) {
        wl_pointer_destroy(pointer);
        pointer = nullptr;
    }
    pointer_focus = nullptr;
    pointer_enter_serial = 0;
}

void WaylandDisplayState::destroy_cursor_shape_device() noexcept {
    if (cursor_shape_device) {
        wp_cursor_shape_device_v1_destroy(cursor_shape_device);
        cursor_shape_device = nullptr;
    }
}

void WaylandDisplayState::disconnect() {
    if (disconnected) return;
    if (display && wl_display_get_error(display) != 0) {
        uint32_t id = 0;
        const wl_interface* interface = nullptr;
        wl_display_get_protocol_error(display, &interface, &id);
        std::fprintf(stderr, "gritty: Wayland protocol error on %s (object %u): %s\n",
            interface ? interface->name : "unknown", id,
            std::strerror(wl_display_get_error(display)));
    }
    disconnected = true;
    if (loop && fd >= 0) loop->remove_fd(fd);
    fd = -1;
    if (disconnect_cb) {
        auto callback = std::move(disconnect_cb);
        disconnect_cb = {};
        callback();
    }
}

void WaylandDisplayState::flush() {
    if (!display || disconnected) return;
    while (true) {
        // wl_display_flush() returns the number of bytes flushed, not just 0.
        const int flushed = wl_display_flush(display);
        if (flushed >= 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN) {
            want_write = true;
            if (loop && fd >= 0) {
                loop->add_fd(fd, IEventLoop::EventReadable | IEventLoop::EventWritable,
                    [this](int, uint32_t events) { handle_fd(events); });
            }
            return;
        }
        // EPIPE means the server closed the socket after a protocol error.
        // Read the pending wl_display.error before tearing down.
        if (errno == EPIPE) return;
        disconnect();
        return;
    }
    if (want_write) {
        want_write = false;
        if (loop && fd >= 0) {
            loop->add_fd(fd, IEventLoop::EventReadable,
                [this](int, uint32_t events) { handle_fd(events); });
        }
    }
}

void WaylandDisplayState::handle_fd(uint32_t events) {
    if (disconnected || !display) return;
    // EPOLLHUP also reports readable when the server sent a final
    // wl_display.error; read it instead of hiding the protocol diagnostic.
    if ((events & IEventLoop::EventError) &&
        !(events & IEventLoop::EventReadable)) {
        disconnect();
        return;
    }
    if (events & IEventLoop::EventWritable) flush();
    if (!(events & IEventLoop::EventReadable) || disconnected) return;

    while (wl_display_prepare_read(display) != 0) {
        if (wl_display_dispatch_pending(display) < 0) {
            disconnect();
            return;
        }
    }

    flush();
    if (disconnected) {
        wl_display_cancel_read(display);
        return;
    }

    if (wl_display_read_events(display) < 0) {
        disconnect();
        return;
    }
    if (wl_display_dispatch_pending(display) < 0) {
        disconnect();
        return;
    }
    flush();
    if (wl_display_get_error(display) != 0) disconnect();
}

bool WaylandDisplayState::ensure_cursor_theme(double scale) {
    if (!shm || !compositor) return false;
    const int int_scale = std::max(1, static_cast<int>(std::ceil(scale)));
    if (cursor_theme && cursor_theme_scale == int_scale) return true;
    if (cursor_theme) {
        wl_cursor_theme_destroy(cursor_theme);
        cursor_theme = nullptr;
    }
    cursor_theme = wl_cursor_theme_load(nullptr, 24 * int_scale, shm);
    cursor_theme_scale = int_scale;
    if (!cursor_theme) return false;
    if (!cursor_surface) cursor_surface = wl_compositor_create_surface(compositor);
    if (cursor_surface) wl_surface_set_buffer_scale(cursor_surface, int_scale);
    return cursor_surface != nullptr;
}

void WaylandDisplayState::apply_cursor(MouseCursorShape shape) {
    if (!pointer || !pointer_focus || pointer_enter_serial == 0) return;

    if (shape == MouseCursorShape::Hidden) {
        wl_pointer_set_cursor(pointer, pointer_enter_serial, nullptr, 0, 0);
        return;
    }

    if (cursor_shape_device) {
        wp_cursor_shape_device_v1_set_shape(
            cursor_shape_device, pointer_enter_serial, cursor_protocol_shape(shape));
        return;
    }

    if (!ensure_cursor_theme(pointer_focus->scale())) return;
    const char* name = cursor_theme_name(shape);
    wl_cursor* cursor = name ? wl_cursor_theme_get_cursor(cursor_theme, name) : nullptr;
    if (!cursor || cursor->image_count == 0) {
        cursor = wl_cursor_theme_get_cursor(cursor_theme, "default");
    }
    if (!cursor || cursor->image_count == 0) return;

    wl_cursor_image* image = cursor->images[0];
    const int int_scale = std::max(1, cursor_theme_scale);
    wl_pointer_set_cursor(
        pointer, pointer_enter_serial, cursor_surface,
        image->hotspot_x / int_scale, image->hotspot_y / int_scale);
    wl_surface_attach(cursor_surface, wl_cursor_image_get_buffer(image), 0, 0);
    wl_surface_damage_buffer(cursor_surface, 0, 0, image->width, image->height);
    wl_surface_commit(cursor_surface);
}

int WaylandDisplayState::find_output_scale(wl_output* output) const noexcept {
    for (const auto& entry : outputs) {
        if (entry.output == output) return entry.scale;
    }
    return 1;
}

void WaylandDisplayState::notify_output_scale(wl_output* output, int32_t scale) {
    for (const auto& entry : outputs) {
        if (entry.output != output) continue;
        for (const auto& [surface, window] : surfaces) {
            (void)surface;
            if (window) window->on_output_scale(output, scale);
        }
        return;
    }
}

namespace {

// Listener tables are defined below; registry/seat handlers bind them when
// globals arrive during the initial roundtrip.
extern const wl_seat_listener kSeatListener;
extern const wl_keyboard_listener kKeyboardListener;
extern const wl_pointer_listener kPointerListener;
extern const wl_output_listener kOutputListener;
extern const xdg_wm_base_listener kWmBaseListener;

void registry_global(
    void* data,
    wl_registry* registry,
    uint32_t name,
    const char* interface,
    uint32_t version
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        state.compositor = static_cast<wl_compositor*>(wl_registry_bind(
            registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        state.shm = static_cast<wl_shm*>(wl_registry_bind(
            registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        state.seat = static_cast<wl_seat*>(wl_registry_bind(
            registry, name, &wl_seat_interface, std::min(version, 9u)));
        wl_seat_add_listener(state.seat, &kSeatListener, &state);
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
        state.wm_base = static_cast<xdg_wm_base*>(wl_registry_bind(
            registry, name, &xdg_wm_base_interface, std::min(version, 6u)));
        xdg_wm_base_add_listener(state.wm_base, &kWmBaseListener, &state);
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto* output = static_cast<wl_output*>(wl_registry_bind(
            registry, name, &wl_output_interface, std::min(version, 2u)));
        state.outputs.push_back({output, name, 1});
        wl_output_add_listener(output, &kOutputListener, &state);
    } else if (std::strcmp(interface, wp_viewporter_interface.name) == 0) {
        state.viewporter = static_cast<wp_viewporter*>(wl_registry_bind(
            registry, name, &wp_viewporter_interface, 1));
    } else if (std::strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0) {
        state.fractional_scale_manager =
            static_cast<wp_fractional_scale_manager_v1*>(wl_registry_bind(
                registry, name, &wp_fractional_scale_manager_v1_interface, 1));
    } else if (std::strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        state.decoration_manager = static_cast<zxdg_decoration_manager_v1*>(
            wl_registry_bind(registry, name, &zxdg_decoration_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wp_cursor_shape_manager_v1_interface.name) == 0) {
        state.cursor_shape_manager = static_cast<wp_cursor_shape_manager_v1*>(
            wl_registry_bind(registry, name, &wp_cursor_shape_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wl_data_device_manager_interface.name) == 0) {
        state.data_device_manager = static_cast<wl_data_device_manager*>(
            wl_registry_bind(registry, name, &wl_data_device_manager_interface,
                std::min(version, 3u)));
    } else if (std::strcmp(
                   interface, zwp_primary_selection_device_manager_v1_interface.name) == 0) {
        state.primary_selection_manager =
            static_cast<zwp_primary_selection_device_manager_v1*>(wl_registry_bind(
                registry, name, &zwp_primary_selection_device_manager_v1_interface, 1));
    } else if (std::strcmp(interface, zwp_text_input_manager_v3_interface.name) == 0) {
        state.text_input_manager = static_cast<zwp_text_input_manager_v3*>(
            wl_registry_bind(registry, name, &zwp_text_input_manager_v3_interface, 1));
    } else if (std::strcmp(interface, xdg_activation_v1_interface.name) == 0) {
        state.activation = static_cast<xdg_activation_v1*>(
            wl_registry_bind(registry, name, &xdg_activation_v1_interface, 1));
    }
}

void registry_global_remove(void* data, wl_registry*, uint32_t name) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    auto it = std::find_if(state.outputs.begin(), state.outputs.end(),
        [name](const auto& entry) { return entry.name == name; });
    if (it == state.outputs.end()) return;
    for (const auto& [surface, window] : state.surfaces) {
        (void)surface;
        if (window) window->on_output_removed(it->output);
    }
    wl_output_destroy(it->output);
    state.outputs.erase(it);
}

void wm_base_ping(void* data, xdg_wm_base* wm_base, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(wm_base, serial);
}

const xdg_wm_base_listener kWmBaseListener = {
    .ping = wm_base_ping,
};

void seat_capabilities(void* data, wl_seat* seat, uint32_t capabilities) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !state.keyboard) {
        state.keyboard = wl_seat_get_keyboard(seat);
        if (state.keyboard) {
            wl_keyboard_add_listener(state.keyboard, &kKeyboardListener, &state);
        }
    } else if (!(capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && state.keyboard) {
        state.xkb.cancel_repeat();
        state.xkb.reset();
        state.destroy_keyboard();
    }

    if ((capabilities & WL_SEAT_CAPABILITY_POINTER) && !state.pointer) {
        state.pointer = wl_seat_get_pointer(seat);
        if (state.pointer) {
            wl_pointer_add_listener(state.pointer, &kPointerListener, &state);
            if (state.cursor_shape_manager) {
                state.cursor_shape_device =
                    wp_cursor_shape_manager_v1_get_pointer(
                        state.cursor_shape_manager, state.pointer);
            }
        }
    } else if (!(capabilities & WL_SEAT_CAPABILITY_POINTER) && state.pointer) {
        state.destroy_pointer();
    }
}

void seat_name(void* data, wl_seat* seat, const char* name) {
    (void)data;
    (void)seat;
    (void)name;
}

const wl_seat_listener kSeatListener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

void keyboard_keymap(
    void* data,
    wl_keyboard*,
    uint32_t format,
    int32_t fd,
    uint32_t size
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.xkb.set_keymap(fd, format, size);
}

void keyboard_enter(
    void* data,
    wl_keyboard*,
    uint32_t serial,
    wl_surface* surface,
    wl_array* keys
) {
    (void)keys;
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.last_serial = serial;
    state.keyboard_focus = state.surfaces.empty()
        ? nullptr
        : [&] {
              const auto it = state.surfaces.find(surface);
              return it == state.surfaces.end() ? nullptr : it->second;
          }();
    state.xkb.reset();
    if (state.keyboard_focus) state.keyboard_focus->on_user_activity();
}

void keyboard_leave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.xkb.cancel_repeat();
    state.xkb.reset();
    state.keyboard_focus = nullptr;
}

void keyboard_key(
    void* data,
    wl_keyboard*,
    uint32_t serial,
    uint32_t,
    uint32_t key,
    uint32_t key_state
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.last_serial = serial;
    if (!state.keyboard_focus) return;
    const auto action = key_state == WL_KEYBOARD_KEY_STATE_PRESSED
        ? input::KeyAction::Press
        : input::KeyAction::Release;
    state.xkb.key_event(key + 8, action);
}

void keyboard_modifiers(
    void* data,
    wl_keyboard*,
    uint32_t,
    uint32_t depressed,
    uint32_t latched,
    uint32_t locked,
    uint32_t group
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.xkb.set_modifiers(depressed, latched, locked, group);
}

void keyboard_repeat_info(void* data, wl_keyboard*, int32_t rate, int32_t delay) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.xkb.set_repeat_info(rate, delay);
}

const wl_keyboard_listener kKeyboardListener = {
    .keymap = keyboard_keymap,
    .enter = keyboard_enter,
    .leave = keyboard_leave,
    .key = keyboard_key,
    .modifiers = keyboard_modifiers,
    .repeat_info = keyboard_repeat_info,
};

void send_button_event(
    WaylandDisplayState& state,
    input::MouseButton button,
    input::MouseAction action
) {
    if (!state.pointer_focus) return;
    input::MouseEvent event;
    event.button = button;
    event.action = action;
    const double scale = state.pointer_focus->scale();
    event.pixel_x = static_cast<int>(std::lround(state.pointer_x * scale));
    event.pixel_y = static_cast<int>(std::lround(state.pointer_y * scale));
    event.mods = state.xkb.modifiers();
    state.pointer_focus->on_mouse_event(event);
}

void scroll_steps(WaylandDisplayState& state, std::vector<input::MouseButton> steps) {
    for (auto button : steps) {
        send_button_event(state, button, input::MouseAction::Press);
    }
}

void pointer_enter(
    void* data,
    wl_pointer*,
    uint32_t serial,
    wl_surface* surface,
    wl_fixed_t surface_x,
    wl_fixed_t surface_y
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.last_serial = serial;
    state.pointer_enter_serial = serial;
    const auto it = state.surfaces.find(surface);
    state.pointer_focus = it == state.surfaces.end() ? nullptr : it->second;
    state.pointer_x = wl_fixed_to_double(surface_x);
    state.pointer_y = wl_fixed_to_double(surface_y);
    state.pointer_button = input::MouseButton::None;
    state.axis_has_value120 = false;
    state.axis_has_discrete = false;
    state.xkb.scroll().reset();
    if (state.pointer_focus) {
        state.pointer_focus->on_user_activity();
        state.apply_cursor(state.pointer_focus->cursor_shape());
    }
}

void pointer_leave(void* data, wl_pointer*, uint32_t, wl_surface*) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.pointer_focus = nullptr;
    state.pointer_enter_serial = 0;
    state.pointer_button = input::MouseButton::None;
    state.axis_has_value120 = false;
    state.axis_has_discrete = false;
    state.xkb.scroll().reset();
}

void pointer_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t x, wl_fixed_t y) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.pointer_x = wl_fixed_to_double(x);
    state.pointer_y = wl_fixed_to_double(y);
    if (!state.pointer_focus) return;
    send_button_event(state, state.pointer_button, input::MouseAction::Move);
    state.pointer_focus->on_user_activity();
}

void pointer_button(
    void* data,
    wl_pointer*,
    uint32_t serial,
    uint32_t,
    uint32_t button,
    uint32_t button_state
) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.last_serial = serial;
    if (!state.pointer_focus) return;
    const auto mapped = mouse_button_from_linux(button);
    if (mapped == input::MouseButton::None) return;
    const bool pressed = button_state == WL_POINTER_BUTTON_STATE_PRESSED;
    send_button_event(
        state, mapped, pressed ? input::MouseAction::Press : input::MouseAction::Release);
    if (pressed) state.pointer_button = mapped;
    else if (state.pointer_button == mapped) state.pointer_button = input::MouseButton::None;
    state.pointer_focus->on_user_activity();
}

void pointer_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (state.axis_has_value120 || state.axis_has_discrete) return;
    scroll_steps(state,
        state.xkb.scroll().add_continuous(wl_fixed_to_double(value)));
}

void pointer_frame(void* data, wl_pointer*) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    state.axis_has_value120 = false;
    state.axis_has_discrete = false;
}

void pointer_axis_source(void* data, wl_pointer*, uint32_t) {
    (void)data;
}

#if defined(WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
void pointer_axis_relative_direction(void* data, wl_pointer*, uint32_t, uint32_t) {
    (void)data;
}
#endif

void pointer_axis_stop(void* data, wl_pointer*, uint32_t, uint32_t) {
    (void)data;
}

void pointer_axis_discrete(void* data, wl_pointer*, uint32_t axis, int32_t discrete) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    if (state.axis_has_value120) return;
    state.axis_has_discrete = true;
    scroll_steps(state, state.xkb.scroll().add_discrete(discrete));
}

#if defined(WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
void pointer_axis_value120(void* data, wl_pointer*, uint32_t axis, int32_t value120) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
    state.axis_has_value120 = true;
    scroll_steps(state, state.xkb.scroll().add_value120(value120));
}
#endif

const wl_pointer_listener kPointerListener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
#if defined(WL_POINTER_AXIS_VALUE120_SINCE_VERSION)
    .axis_value120 = pointer_axis_value120,
#endif
#if defined(WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION)
    .axis_relative_direction = pointer_axis_relative_direction,
#endif
#if defined(WL_POINTER_WARP_SINCE_VERSION)
    .warp = nullptr,
#endif
};

void output_geometry(
    void* data,
    wl_output*,
    int32_t,
    int32_t,
    int32_t,
    int32_t,
    int32_t,
    const char*,
    const char*,
    int32_t
) {
    (void)data;
}

void output_mode(void* data, wl_output*, uint32_t, int32_t, int32_t, int32_t) {
    (void)data;
}

void output_done(void* data, wl_output*) {
    (void)data;
}

void output_scale(void* data, wl_output* output, int32_t scale) {
    auto& state = *static_cast<WaylandDisplayState*>(data);
    for (auto& entry : state.outputs) {
        if (entry.output != output) continue;
        entry.scale = std::max(1, scale);
        state.notify_output_scale(output, entry.scale);
        return;
    }
}

void output_name(void* data, wl_output*, const char*) {
    (void)data;
}

void output_description(void* data, wl_output*, const char*) {
    (void)data;
}

const wl_output_listener kOutputListener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

const wl_registry_listener kRegistryListener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

} // namespace

WaylandDisplay::WaylandDisplay() : impl_(std::make_unique<WaylandDisplayState>()) {
    WaylandDisplayState* state = impl_.get();
    state->xkb.set_key_callback([state](const input::KeyEvent& event) {
        if (state->keyboard_focus) state->keyboard_focus->on_key_event(event);
    });
}

WaylandDisplay::~WaylandDisplay() {
    detach();
}

bool WaylandDisplay::connect() {
    auto& state = *impl_;
    if (state.display) return true;

    state.display = wl_display_connect(nullptr);
    if (!state.display) return false;

    state.fd = wl_display_get_fd(state.display);
    const int flags = ::fcntl(state.fd, F_GETFL, 0);
    if (flags >= 0) (void)::fcntl(state.fd, F_SETFL, flags | O_NONBLOCK);

    state.registry = wl_display_get_registry(state.display);
    if (!state.registry) return false;
    wl_registry_add_listener(state.registry, &kRegistryListener, &state);

    // First roundtrip discovers globals; the second delivers seat
    // capabilities and output scale events created by those binds.
    if (wl_display_roundtrip(state.display) < 0) return false;
    if (wl_display_roundtrip(state.display) < 0) return false;

    if (!(state.compositor && state.shm && state.wm_base)) return false;

    if (!state.clipboard) {
        state.clipboard = std::make_unique<WaylandClipboard>(*this);
    }
    if (!state.ime) {
        state.ime = std::make_unique<WaylandIme>(*this);
    }
    return true;
}

void WaylandDisplay::attach(EpollRunLoop& loop) {
    auto& state = *impl_;
    if (!state.display || state.fd < 0) return;
    state.loop = &loop;
    state.xkb.set_loop(loop);
    WaylandDisplayState* state_ptr = impl_.get();
    loop.add_fd(state.fd, IEventLoop::EventReadable,
        [state_ptr](int, uint32_t events) { state_ptr->handle_fd(events); });
}

void WaylandDisplay::detach() {
    auto& state = *impl_;
    if (state.loop && state.fd >= 0) state.loop->remove_fd(state.fd);
    state.loop = nullptr;
    state.xkb.clear_loop();
}

void WaylandDisplay::flush() {
    impl_->flush();
}

bool WaylandDisplay::connected() const noexcept {
    return impl_->display && !impl_->disconnected;
}

wl_display* WaylandDisplay::display() const noexcept { return impl_->display; }
wl_compositor* WaylandDisplay::compositor() const noexcept { return impl_->compositor; }
wl_shm* WaylandDisplay::shm() const noexcept { return impl_->shm; }
wl_seat* WaylandDisplay::seat() const noexcept { return impl_->seat; }
xdg_wm_base* WaylandDisplay::wm_base() const noexcept { return impl_->wm_base; }
wp_viewporter* WaylandDisplay::viewporter() const noexcept { return impl_->viewporter; }
wp_fractional_scale_manager_v1* WaylandDisplay::fractional_scale_manager() const noexcept {
    return impl_->fractional_scale_manager;
}
zxdg_decoration_manager_v1* WaylandDisplay::decoration_manager() const noexcept {
    return impl_->decoration_manager;
}
wp_cursor_shape_manager_v1* WaylandDisplay::cursor_shape_manager() const noexcept {
    return impl_->cursor_shape_manager;
}
wl_data_device_manager* WaylandDisplay::data_device_manager() const noexcept {
    return impl_->data_device_manager;
}
zwp_primary_selection_device_manager_v1*
WaylandDisplay::primary_selection_manager() const noexcept {
    return impl_->primary_selection_manager;
}
zwp_text_input_manager_v3* WaylandDisplay::text_input_manager() const noexcept {
    return impl_->text_input_manager;
}
xdg_activation_v1* WaylandDisplay::activation() const noexcept {
    return impl_->activation;
}

EpollRunLoop* WaylandDisplay::loop() const noexcept { return impl_->loop; }

WaylandClipboard* WaylandDisplay::clipboard() const noexcept {
    return impl_->clipboard.get();
}

uint32_t WaylandDisplay::last_serial() const noexcept { return impl_->last_serial; }

uint32_t WaylandDisplay::pointer_enter_serial() const noexcept {
    return impl_->pointer_enter_serial;
}

int WaylandDisplay::output_scale(wl_output* output) const noexcept {
    return impl_->find_output_scale(output);
}

void WaylandDisplay::register_surface(wl_surface* surface, WaylandSurface* window) {
    impl_->surfaces[surface] = window;
}

void WaylandDisplay::unregister_surface(wl_surface* surface) {
    auto& state = *impl_;
    const auto it = state.surfaces.find(surface);
    if (it == state.surfaces.end()) return;
    WaylandSurface* window = it->second;
    if (state.ime) state.ime->surface_destroyed(*window);
    state.surfaces.erase(it);
    if (state.keyboard_focus == window) {
        state.xkb.cancel_repeat();
        state.keyboard_focus = nullptr;
    }
    if (state.pointer_focus == window) {
        state.pointer_focus = nullptr;
        state.pointer_enter_serial = 0;
        state.pointer_button = input::MouseButton::None;
    }
}

WaylandSurface* WaylandDisplay::lookup_surface(wl_surface* surface) const noexcept {
    const auto it = impl_->surfaces.find(surface);
    return it == impl_->surfaces.end() ? nullptr : it->second;
}

void WaylandDisplay::set_disconnect_callback(std::function<void()> cb) {
    impl_->disconnect_cb = std::move(cb);
}

void WaylandDisplay::update_cursor(WaylandSurface& surface, MouseCursorShape shape) {
    if (impl_->pointer_focus == &surface && impl_->pointer_enter_serial != 0) {
        impl_->apply_cursor(shape);
    }
}

void WaylandDisplay::request_clipboard_paste(
    std::function<void(std::string_view)> callback
) {
    if (impl_->clipboard) {
        impl_->clipboard->request_clipboard_paste(std::move(callback));
    }
}

void WaylandDisplay::request_primary_paste(
    std::function<void(std::string_view)> callback
) {
    if (impl_->clipboard) {
        impl_->clipboard->request_primary_paste(std::move(callback));
    }
}

void WaylandDisplay::update_ime_cursor_rect(
    WaylandSurface& surface,
    const IWindowSurface::CursorRect& rect
) {
    if (impl_->ime) impl_->ime->update_cursor_rect(surface, rect);
}

} // namespace gritty::platform::wayland
