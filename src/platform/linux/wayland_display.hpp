#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

#include <wayland-client.h>

#include "platform/pal_interfaces.hpp"

struct xdg_wm_base;
struct wp_viewporter;
struct wp_fractional_scale_manager_v1;
struct zxdg_decoration_manager_v1;
struct wp_cursor_shape_manager_v1;
struct zwp_primary_selection_device_manager_v1;
struct zwp_text_input_manager_v3;
struct xdg_activation_v1;

namespace gritty::platform::wayland {

class EpollRunLoop;
class WaylandClipboard;
class WaylandIme;
class WaylandSurface;
struct WaylandDisplayState;

// Shared Wayland connection: registry globals, seat keyboard/pointer routing,
// cursor shapes and the foot-style epoll integration. Windows are created and
// destroyed by WaylandSurface; this class only routes events to them.
class WaylandDisplay final {
public:
    WaylandDisplay();
    ~WaylandDisplay();

    WaylandDisplay(const WaylandDisplay&) = delete;
    WaylandDisplay& operator=(const WaylandDisplay&) = delete;

    // Connects and performs the registry roundtrips. Required globals are
    // wl_compositor, wl_shm and xdg_wm_base.
    bool connect();
    void attach(EpollRunLoop& loop);
    void detach();
    void flush();

    [[nodiscard]] bool connected() const noexcept;
    [[nodiscard]] wl_display* display() const noexcept;
    [[nodiscard]] wl_compositor* compositor() const noexcept;
    [[nodiscard]] wl_shm* shm() const noexcept;
    [[nodiscard]] wl_seat* seat() const noexcept;
    [[nodiscard]] xdg_wm_base* wm_base() const noexcept;
    [[nodiscard]] wp_viewporter* viewporter() const noexcept;
    [[nodiscard]] wp_fractional_scale_manager_v1*
        fractional_scale_manager() const noexcept;
    [[nodiscard]] zxdg_decoration_manager_v1* decoration_manager() const noexcept;
    [[nodiscard]] wp_cursor_shape_manager_v1* cursor_shape_manager() const noexcept;
    [[nodiscard]] wl_data_device_manager* data_device_manager() const noexcept;
    [[nodiscard]] zwp_primary_selection_device_manager_v1*
        primary_selection_manager() const noexcept;
    [[nodiscard]] zwp_text_input_manager_v3* text_input_manager() const noexcept;
    [[nodiscard]] xdg_activation_v1* activation() const noexcept;

    [[nodiscard]] EpollRunLoop* loop() const noexcept;
    [[nodiscard]] WaylandClipboard* clipboard() const noexcept;
    [[nodiscard]] uint32_t last_serial() const noexcept;
    [[nodiscard]] uint32_t pointer_enter_serial() const noexcept;
    [[nodiscard]] int output_scale(wl_output* output) const noexcept;

    void register_surface(wl_surface* surface, WaylandSurface* window);
    void unregister_surface(wl_surface* surface);
    [[nodiscard]] WaylandSurface* lookup_surface(wl_surface* surface) const noexcept;

    void set_disconnect_callback(std::function<void()> cb);
    // Applies `shape` if the pointer is currently over a window. WaylandSurface
    // calls this from set_cursor_shape().
    void update_cursor(WaylandSurface& surface, MouseCursorShape shape);

    // Clipboard / primary selection paste requests.
    void request_clipboard_paste(std::function<void(std::string_view)> callback);
    void request_primary_paste(std::function<void(std::string_view)> callback);
    // IME candidate-window placement.
    void update_ime_cursor_rect(
        WaylandSurface& surface,
        const IWindowSurface::CursorRect& rect);

private:
    std::unique_ptr<WaylandDisplayState> impl_;
};

} // namespace gritty::platform::wayland
