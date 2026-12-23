#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "input/input_events.hpp"
#include "platform/pal_interfaces.hpp"

struct wl_output;
struct wl_surface;

namespace gritty::platform::wayland {

class WaylandDisplay;
struct WaylandSurfaceState;

// XDG toplevel + wl_shm surface. Decoration support is server-side only; when
// the compositor has no zxdg_decoration_manager_v1 (or asks for CSD), the
// window is treated as borderless. No software titlebar is ever drawn.
class WaylandSurface final : public IWindowSurface {
public:
    WaylandSurface(
        WaylandDisplay& display,
        int width = 0,
        int height = 0,
        double scale = 1.0);
    ~WaylandSurface() override;

    WaylandSurface(const WaylandSurface&) = delete;
    WaylandSurface& operator=(const WaylandSurface&) = delete;

    void resize(int pixel_width, int pixel_height, double scale) override;
    pixman_image_t* get_back_buffer() override;
    pixman_image_t* get_back_buffer_for_frame(bool full_redraw) override;
    [[nodiscard]] bool uses_overwrite_region() const noexcept override { return true; }
    pixman_image_t* get_back_buffer_for_frame(
        bool full_redraw, const util::PixmanRegion* overwrite_region) override;
    [[nodiscard]] pixman_image_t* displayed_buffer() const noexcept override;
    [[nodiscard]] bool is_ready() const noexcept override;
    void present(const util::PixmanRegion& damage) override;
    bool request_frame() override;
    [[nodiscard]] bool supports_frame_pacing() const noexcept override { return true; }
    [[nodiscard]] bool frame_in_flight() const noexcept override;

    [[nodiscard]] int pixel_width() const noexcept override;
    [[nodiscard]] int pixel_height() const noexcept override;
    [[nodiscard]] double scale() const noexcept override;

    void set_title(const std::string& title) override;
    void set_transparent(bool transparent) override;
    void set_decorations(WindowDecorations decorations) override;
    [[nodiscard]] WindowDecorations decorations() const noexcept override;
    void set_cursor_shape(MouseCursorShape shape) override;
    [[nodiscard]] MouseCursorShape cursor_shape() const noexcept;

    void open_url(std::string_view url) override;
    void send_notification(std::string_view title, std::string_view body) override;
    void ring_bell() override;

    void set_startup_mode(WindowStartupMode mode) noexcept;
    void set_app_id(std::string app_id);
    void show_window(const std::string& title = "Gritty");
    void focus_window();

    enum class ZoomAction : uint8_t { In = 0, Out = 1, Reset = 2 };

    void set_key_callback(KeyCallback cb) override;
    void set_text_commit_callback(TextCommitCallback cb) override;
    void set_preedit_callback(PreeditCallback cb) override;
    void set_paste_callback(PasteCallback cb) override;
    void set_mouse_callback(MouseCallback cb) override;
    void set_resize_callback(ResizeCallback cb) override;
    void set_close_callback(CloseCallback cb) override;
    void set_frame_ready_callback(FrameReadyCallback cb) override;
    void set_focus_callback(FocusCallback cb) override;
    void set_cursor_rect_provider(CursorRectProvider cb) override;
    void set_mouse_reporting_provider(MouseReportingProvider cb) override;
    [[nodiscard]] CursorRect cursor_rect() const noexcept;

    void set_quit_request_callback(std::function<void()> cb);
    void set_new_window_callback(std::function<void()> cb);
    void set_activity_callback(std::function<void()> cb);
    void set_zoom_callback(std::function<void(ZoomAction)> cb);

    // Internal bridge for WaylandDisplay/listeners.
    void on_key_event(const input::KeyEvent& event);
    void on_mouse_event(const input::MouseEvent& event);
    void on_user_activity();
    void on_text_commit(std::string_view text);
    void on_preedit(std::string_view text, size_t sel_start, size_t sel_end);
    void on_output_scale(wl_output* output, int32_t scale);
    void on_output_removed(wl_output* output);

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] wl_surface* surface() const noexcept;

private:
    std::unique_ptr<WaylandSurfaceState> impl_;
};

// Desktop integration safety filter, unit-tested without a compositor.
[[nodiscard]] bool is_safe_external_url(std::string_view url) noexcept;

} // namespace gritty::platform::wayland
