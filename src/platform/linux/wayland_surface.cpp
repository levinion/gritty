// XDG toplevel, fractional scaling, wl_shm presentation and damage tracking
// adapted from foot: wayland.c (MIT). Copyright (c) 2019 Daniel Eklöf.
// MIT license: third-party/foot-LICENSE.txt.
#include "platform/linux/wayland_surface.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wayland-client.h>

#include "fractional-scale-v1-client-protocol.h"
#include "platform/linux/epoll_loop.hpp"
#include "platform/linux/shm_pool.hpp"
#include "platform/linux/wayland_display.hpp"
#include "viewporter-client-protocol.h"
#include "xdg-activation-v1-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-shell-client-protocol.h"

namespace gritty::platform::wayland {
namespace {

constexpr int kBufferTrimDelayMs = 2000;

void close_inherited_fds() noexcept {
    for (int fd = 3; fd < 1024; ++fd) ::close(fd);
}

// Double-fork so helpers are reparented to PID 1. The intermediate child is
// reaped here; PosixPty's waitpid() keeps the default SIGCHLD behavior.
void spawn_detached(const char* program, const std::vector<std::string>& args) {
    if (!program) return;
    const pid_t pid = ::fork();
    if (pid < 0) return;
    if (pid == 0) {
        (void)::setsid();
        const pid_t grandchild = ::fork();
        if (grandchild < 0) ::_exit(127);
        if (grandchild > 0) ::_exit(0);

        const int devnull = ::open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            (void)::dup2(devnull, STDIN_FILENO);
            (void)::dup2(devnull, STDOUT_FILENO);
            (void)::dup2(devnull, STDERR_FILENO);
            if (devnull > STDERR_FILENO) ::close(devnull);
        }
        close_inherited_fds();

        std::vector<char*> argv;
        argv.reserve(args.size() + 2);
        argv.push_back(const_cast<char*>(program));
        for (const auto& arg : args) {
            argv.push_back(const_cast<char*>(arg.c_str()));
        }
        argv.push_back(nullptr);
        ::execvp(program, argv.data());
        ::_exit(127);
    }
    while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
}

bool scheme_prefix(std::string_view url, std::string_view prefix) noexcept {
    if (url.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        const char c = url[i];
        const char lowered =
            c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        if (lowered != prefix[i]) return false;
    }
    return true;
}

} // namespace

bool is_safe_external_url(std::string_view url) noexcept {
    if (url.empty() || url.front() == '-') return false;
    for (const char c : url) {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20 || byte == 0x7f) return false;
    }
    return scheme_prefix(url, "http://") ||
        scheme_prefix(url, "https://") ||
        scheme_prefix(url, "mailto:") ||
        scheme_prefix(url, "file://");
}

struct WaylandSurfaceState {
    struct LifeToken {
        bool alive{true};
    };

    WaylandDisplay* display{nullptr};
    wl_surface* surface{nullptr};
    xdg_surface* shell_surface{nullptr};
    xdg_toplevel* toplevel{nullptr};
    wp_viewport* viewport{nullptr};
    wp_fractional_scale_v1* fractional_scale{nullptr};
    zxdg_toplevel_decoration_v1* decoration{nullptr};
    wl_callback* frame_cb{nullptr};
    ShmBufferPool buffers;

    std::shared_ptr<LifeToken> life{std::make_shared<LifeToken>()};

    std::string title{"Gritty"};
    std::string app_id;
    WindowStartupMode startup_mode{WindowStartupMode::Windowed};
    WindowDecorations requested_decorations{WindowDecorations::Full};
    WindowDecorations decorations{WindowDecorations::None};
    MouseCursorShape cursor_shape{MouseCursorShape::Default};
    bool transparent{false};
    bool shown{false};
    bool ready{false};
    bool focused{false};

    int initial_logical_width{0};
    int initial_logical_height{0};
    int logical_width{0};
    int logical_height{0};
    int pending_width{0};
    int pending_height{0};
    int pixel_width_{0};
    int pixel_height_{0};
    double scale_{1.0};
    double fractional_scale_{0.0};
    int preferred_buffer_scale_{0};
    std::unordered_map<wl_output*, int> output_scales;

    bool frame_requested_{false};
    bool frame_ready_posted_{false};
    bool retry_on_release_{false};
    bool pending_scale_refresh_{false};
    int opaque_region_w_{-1};
    int opaque_region_h_{-1};
    bool opaque_region_transparent_{false};
    bool opaque_region_valid_{false};

    xdg_activation_token_v1* activation_token{nullptr};
    IWindowSurface::MouseReportingProvider mouse_reporting_provider;
    IWindowSurface::CursorRectProvider cursor_rect_provider;

    std::function<void(const input::KeyEvent&)> key_cb;
    std::function<void(std::string_view)> text_commit_cb;
    std::function<void(std::string_view, size_t, size_t)> preedit_cb;
    std::function<void(std::string_view)> paste_cb;
    std::function<void(const input::MouseEvent&)> mouse_cb;
    std::function<void(int, int, double)> resize_cb;
    std::function<void()> close_cb;
    std::function<void()> frame_ready_cb;
    std::function<void(bool)> focus_cb;
    std::function<void()> quit_request_cb;
    std::function<void()> new_window_cb;
    std::function<void()> activity_cb;
    std::function<void(WaylandSurface::ZoomAction)> zoom_cb;

    WaylandSurfaceState(
        WaylandDisplay& wayland,
        int width,
        int height,
        double scale
    );
    ~WaylandSurfaceState();

    [[nodiscard]] bool valid() const noexcept {
        return surface && shell_surface && toplevel;
    }

    void resize(int pixel_width, int pixel_height, double scale);
    [[nodiscard]] pixman_image_t* get_back_buffer(
        bool full_redraw, const util::PixmanRegion* overwrite_region = nullptr);
    [[nodiscard]] pixman_image_t* displayed_buffer() const noexcept;
    bool request_frame();
    void present(const util::PixmanRegion& damage);
    void on_frame_done(wl_callback* callback);
    void on_buffer_release();
    void post_frame_ready();
    void schedule_buffer_trim();
    void update_opaque_region();
    void apply_decorations();
    void apply_startup_mode();

    void handle_toplevel_configure(int32_t width, int32_t height, bool activated);
    void handle_surface_configure(uint32_t serial);
    void handle_fractional_preferred_scale(uint32_t scale_120);
    void handle_preferred_buffer_scale(int32_t scale);
    void handle_surface_enter(wl_output* output);
    void handle_surface_leave(wl_output* output);
    void refresh_scale();
    void apply_scale_refresh();
    bool update_scale_geometry();
    void on_output_scale(wl_output* output, int32_t scale);
    void on_output_removed(wl_output* output);

    void on_key_event(const input::KeyEvent& event);
    void on_mouse_event(const input::MouseEvent& event);
    void request_clipboard_paste();
    void request_primary_paste();
};

namespace {

void activation_token_done(
    void* data,
    xdg_activation_token_v1* token,
    const char* token_name
) {
    auto* state = static_cast<WaylandSurfaceState*>(data);
    if (state->activation_token == token) state->activation_token = nullptr;
    if (state->display && state->display->activation() && state->surface &&
        token_name) {
        xdg_activation_v1_activate(
            state->display->activation(), token_name, state->surface);
        state->display->flush();
    }
    xdg_activation_token_v1_destroy(token);
}

const xdg_activation_token_v1_listener kActivationTokenListener = {
    .done = activation_token_done,
};

void surface_enter(void* data, wl_surface*, wl_output* output) {
    static_cast<WaylandSurfaceState*>(data)->handle_surface_enter(output);
}

void surface_leave(void* data, wl_surface*, wl_output* output) {
    static_cast<WaylandSurfaceState*>(data)->handle_surface_leave(output);
}

#if defined(WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
void surface_preferred_buffer_scale(void* data, wl_surface*, int32_t scale) {
    static_cast<WaylandSurfaceState*>(data)->handle_preferred_buffer_scale(scale);
}

void surface_preferred_buffer_transform(void* data, wl_surface*, uint32_t) {
    (void)data;
}
#endif

const wl_surface_listener kSurfaceListener = {
    .enter = surface_enter,
    .leave = surface_leave,
#if defined(WL_SURFACE_PREFERRED_BUFFER_SCALE_SINCE_VERSION)
    .preferred_buffer_scale = surface_preferred_buffer_scale,
    .preferred_buffer_transform = surface_preferred_buffer_transform,
#endif
};

void fractional_preferred_scale(
    void* data,
    wp_fractional_scale_v1*,
    uint32_t scale
) {
    static_cast<WaylandSurfaceState*>(data)->handle_fractional_preferred_scale(scale);
}

const wp_fractional_scale_v1_listener kFractionalScaleListener = {
    .preferred_scale = fractional_preferred_scale,
};

void xdg_surface_configure(void* data, xdg_surface*, uint32_t serial) {
    static_cast<WaylandSurfaceState*>(data)->handle_surface_configure(serial);
}

const xdg_surface_listener kXdgSurfaceListener = {
    .configure = xdg_surface_configure,
};

void xdg_toplevel_configure(
    void* data,
    xdg_toplevel*,
    int32_t width,
    int32_t height,
    wl_array* states
) {
    bool activated = false;
    const auto* values = static_cast<const enum xdg_toplevel_state*>(states->data);
    const size_t count = states->size / sizeof(*values);
    for (size_t i = 0; i < count; ++i) {
        if (values[i] == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
    }
    static_cast<WaylandSurfaceState*>(data)->handle_toplevel_configure(
        width, height, activated);
}

void xdg_toplevel_close(void* data, xdg_toplevel*) {
    auto* state = static_cast<WaylandSurfaceState*>(data);
    if (state->close_cb) state->close_cb();
}

#if defined(XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION)
void xdg_toplevel_configure_bounds(
    void* data,
    xdg_toplevel*,
    int32_t width,
    int32_t height
) {
    (void)data;
    (void)width;
    (void)height;
}
#endif

#if defined(XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION)
void xdg_toplevel_wm_capabilities(void* data, xdg_toplevel*, wl_array* caps) {
    (void)data;
    (void)caps;
}
#endif

const xdg_toplevel_listener kXdgToplevelListener = {
    .configure = xdg_toplevel_configure,
    .close = xdg_toplevel_close,
#if defined(XDG_TOPLEVEL_CONFIGURE_BOUNDS_SINCE_VERSION)
    .configure_bounds = xdg_toplevel_configure_bounds,
#endif
#if defined(XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION)
    .wm_capabilities = xdg_toplevel_wm_capabilities,
#endif
};

void decoration_configure(
    void* data,
    zxdg_toplevel_decoration_v1*,
    uint32_t mode
) {
    auto* state = static_cast<WaylandSurfaceState*>(data);
    const bool server_side = mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    state->decorations =
        server_side && state->requested_decorations == WindowDecorations::Full
        ? WindowDecorations::Full
        : WindowDecorations::None;
}

const zxdg_toplevel_decoration_v1_listener kDecorationListener = {
    .configure = decoration_configure,
};

void frame_done(void* data, wl_callback* callback, uint32_t) {
    static_cast<WaylandSurfaceState*>(data)->on_frame_done(callback);
}

const wl_callback_listener kFrameListener = {
    .done = frame_done,
};

} // namespace

WaylandSurfaceState::WaylandSurfaceState(
    WaylandDisplay& wayland,
    int width,
    int height,
    double scale
) : display(&wayland), buffers(wayland.shm()) {
    const double initial_scale = scale > 0.0 ? scale : 1.0;
    if (width > 0 && height > 0) {
        initial_logical_width = std::max(1, static_cast<int>(
            std::lround(width / initial_scale)));
        initial_logical_height = std::max(1, static_cast<int>(
            std::lround(height / initial_scale)));
        logical_width = initial_logical_width;
        logical_height = initial_logical_height;
        pixel_width_ = std::max(1, width);
        pixel_height_ = std::max(1, height);
        scale_ = initial_scale;
    }

    auto* compositor = display->compositor();
    if (!compositor) return;

    surface = wl_compositor_create_surface(compositor);
    if (!surface) return;
    wl_surface_add_listener(surface, &kSurfaceListener, this);

    if (display->viewporter()) {
        viewport = wp_viewporter_get_viewport(display->viewporter(), surface);
    }
    if (display->fractional_scale_manager()) {
        fractional_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(
                display->fractional_scale_manager(), surface);
        if (fractional_scale) {
            wp_fractional_scale_v1_add_listener(
                fractional_scale, &kFractionalScaleListener, this);
        }
    }

    if (!display->wm_base()) return;
    shell_surface = xdg_wm_base_get_xdg_surface(display->wm_base(), surface);
    if (!shell_surface) return;
    xdg_surface_add_listener(shell_surface, &kXdgSurfaceListener, this);

    toplevel = xdg_surface_get_toplevel(shell_surface);
    if (!toplevel) return;
    xdg_toplevel_add_listener(toplevel, &kXdgToplevelListener, this);

    buffers.set_release_callback([this] { on_buffer_release(); });
}

WaylandSurfaceState::~WaylandSurfaceState() {
    life->alive = false;
    if (!display) return;
    if (activation_token) {
        xdg_activation_token_v1_destroy(activation_token);
        activation_token = nullptr;
    }
    if (auto* loop = display->loop()) {
        loop->cancel_scoped_timer(
            reinterpret_cast<uintptr_t>(this), IEventLoop::TimerId::Default);
        loop->cancel_scoped_timer(
            reinterpret_cast<uintptr_t>(this), IEventLoop::TimerId::FrameCoalesce);
    }
    buffers.set_release_callback({});
    display->unregister_surface(surface);

    if (frame_cb) {
        wl_callback_destroy(frame_cb);
        frame_cb = nullptr;
    }
    if (decoration) {
        zxdg_toplevel_decoration_v1_destroy(decoration);
        decoration = nullptr;
    }
    if (toplevel) {
        xdg_toplevel_destroy(toplevel);
        toplevel = nullptr;
    }
    if (shell_surface) {
        xdg_surface_destroy(shell_surface);
        shell_surface = nullptr;
    }
    if (fractional_scale) {
        wp_fractional_scale_v1_destroy(fractional_scale);
        fractional_scale = nullptr;
    }
    if (viewport) {
        wp_viewport_destroy(viewport);
        viewport = nullptr;
    }
    if (surface) {
        wl_surface_destroy(surface);
        surface = nullptr;
    }
}

void WaylandSurfaceState::resize(int pixel_width, int pixel_height, double scale) {
    if (pixel_width <= 0 || pixel_height <= 0) return;
    const double requested_scale = scale > 0.0 ? scale : 1.0;
    initial_logical_width = std::max(1, static_cast<int>(
        std::lround(pixel_width / requested_scale)));
    initial_logical_height = std::max(1, static_cast<int>(
        std::lround(pixel_height / requested_scale)));

    if (ready) return; // The compositor owns window size after mapping.
    logical_width = initial_logical_width;
    logical_height = initial_logical_height;
    pixel_width_ = std::max(1, pixel_width);
    pixel_height_ = std::max(1, pixel_height);
    scale_ = requested_scale;
}

pixman_image_t* WaylandSurfaceState::get_back_buffer(
    bool full_redraw, const util::PixmanRegion* overwrite_region
) {
    if (!ready) return nullptr;
    pixman_image_t* image = buffers.get_back_buffer(full_redraw, overwrite_region);
    if (!image) {
        retry_on_release_ = true;
        return nullptr;
    }
    retry_on_release_ = false;
    return image;
}

pixman_image_t* WaylandSurfaceState::displayed_buffer() const noexcept {
    return buffers.displayed_image();
}

bool WaylandSurfaceState::request_frame() {
    frame_requested_ = true;
    if (!ready) return true;
    if (!frame_cb && !frame_ready_posted_) post_frame_ready();
    return true;
}

void WaylandSurfaceState::post_frame_ready() {
    if (frame_ready_posted_) return;
    auto* loop = display ? display->loop() : nullptr;
    if (!loop) return;
    frame_ready_posted_ = true;
    const std::weak_ptr<LifeToken> weak = life;
    loop->post([this, weak] {
        const auto token = weak.lock();
        if (!token || !token->alive) return;
        frame_ready_posted_ = false;
        if (frame_cb) return;
        if (!frame_requested_ && !retry_on_release_) return;
        frame_requested_ = false;
        retry_on_release_ = false;
        if (frame_ready_cb) frame_ready_cb();
    });
}

void WaylandSurfaceState::on_buffer_release() {
    if (!ready || !retry_on_release_) return;
    if (frame_cb) return; // The frame clock retries after the current commit.
    retry_on_release_ = false;
    post_frame_ready();
}

void WaylandSurfaceState::on_frame_done(wl_callback* callback) {
    if (callback != frame_cb) {
        if (callback) wl_callback_destroy(callback);
        return;
    }
    wl_callback_destroy(frame_cb);
    frame_cb = nullptr;

    const bool need = frame_requested_ || retry_on_release_;
    frame_requested_ = false;
    retry_on_release_ = false;
    if (need && !frame_ready_posted_ && frame_ready_cb) frame_ready_cb();
}

void WaylandSurfaceState::update_opaque_region() {
    if (!surface) return;
    if (transparent) {
        wl_surface_set_opaque_region(surface, nullptr);
        return;
    }
    wl_region* region = wl_compositor_create_region(display->compositor());
    if (!region) return;
    wl_region_add(region, 0, 0, logical_width, logical_height);
    wl_surface_set_opaque_region(surface, region);
    wl_region_destroy(region);
}

void WaylandSurfaceState::schedule_buffer_trim() {
    if (!display) return;
    auto* loop = display->loop();
    if (!loop) return;
    loop->set_scoped_timer(
        reinterpret_cast<uintptr_t>(this), IEventLoop::TimerId::Default,
        kBufferTrimDelayMs, [this] { buffers.release_spare_buffers(); });
}

void WaylandSurfaceState::present(const util::PixmanRegion& damage) {
    if (!ready || !valid() || !display->connected()) return;
    if (!buffers.valid()) return;

    wl_buffer* buffer = buffers.prepare_present();
    if (!buffer) return;

    wl_surface_attach(surface, buffer, 0, 0);
    bool full_damage = damage.empty();
    if (full_damage) {
        wl_surface_damage_buffer(surface, 0, 0, pixel_width_, pixel_height_);
    } else {
        int count = 0;
        const auto* boxes = damage.rects(&count);
        for (int i = 0; i < count; ++i) {
            const auto& box = boxes[i];
            if (box.x2 <= box.x1 || box.y2 <= box.y1) continue;
            wl_surface_damage_buffer(
                surface, box.x1, box.y1, box.x2 - box.x1, box.y2 - box.y1);
        }
    }
    if (!opaque_region_valid_ || opaque_region_w_ != logical_width ||
        opaque_region_h_ != logical_height ||
        opaque_region_transparent_ != transparent) {
        update_opaque_region();
        opaque_region_w_ = logical_width;
        opaque_region_h_ = logical_height;
        opaque_region_transparent_ = transparent;
        opaque_region_valid_ = true;
    }

    if (!frame_cb) {
        frame_cb = wl_surface_frame(surface);
        if (frame_cb) wl_callback_add_listener(frame_cb, &kFrameListener, this);
    }
    wl_surface_commit(surface);
    display->flush();
    buffers.did_present(full_damage ? nullptr : &damage);
    frame_requested_ = false;
    schedule_buffer_trim();
}

void WaylandSurfaceState::handle_toplevel_configure(
    int32_t width,
    int32_t height,
    bool activated
) {
    if (width > 0 && height > 0) {
        pending_width = width;
        pending_height = height;
    }
    if (activated != focused) {
        focused = activated;
        if (focus_cb) focus_cb(activated);
    }
}

void WaylandSurfaceState::handle_surface_configure(uint32_t serial) {
    if (!shell_surface) return;
    xdg_surface_ack_configure(shell_surface, serial);

    if (pending_width > 0 && pending_height > 0) {
        logical_width = pending_width;
        logical_height = pending_height;
    } else if (logical_width <= 0 || logical_height <= 0) {
        logical_width = std::max(1, initial_logical_width > 0 ? initial_logical_width : 640);
        logical_height = std::max(1, initial_logical_height > 0 ? initial_logical_height : 480);
    }

    const bool first = !ready;
    const bool scale_pending = pending_scale_refresh_;
    if (auto* loop = display->loop()) {
        loop->cancel_scoped_timer(
            reinterpret_cast<uintptr_t>(this), IEventLoop::TimerId::FrameCoalesce);
    }
    pending_scale_refresh_ = false;
    ready = true;
    const bool changed = update_scale_geometry();

    if (changed || scale_pending) {
        if (resize_cb) resize_cb(pixel_width_, pixel_height_, scale_);
        // A resize callback normally renders and creates the frame callback.
        // If it couldn't (e.g. the pool is under backpressure), still wake the
        // renderer for the initial-ready / resize transition.
        if (!frame_cb && frame_ready_cb) frame_ready_cb();
    } else if (first) {
        if (frame_ready_cb) frame_ready_cb();
    }

    // A configure must be followed by a commit. If a render callback didn't
    // create a frame callback, apply the ack with a no-buffer commit.
    if (!frame_cb) wl_surface_commit(surface);
    display->flush();
}

void WaylandSurfaceState::handle_fractional_preferred_scale(uint32_t scale_120) {
    const double scale = static_cast<double>(scale_120) / 120.0;
    if (scale <= 0.0 || scale == fractional_scale_) return;
    fractional_scale_ = scale;
    refresh_scale();
}

void WaylandSurfaceState::handle_preferred_buffer_scale(int32_t scale) {
    if (scale <= 0 || scale == preferred_buffer_scale_) return;
    preferred_buffer_scale_ = scale;
    refresh_scale();
}

void WaylandSurfaceState::handle_surface_enter(wl_output* output) {
    output_scales[output] = display->output_scale(output);
    refresh_scale();
}

void WaylandSurfaceState::handle_surface_leave(wl_output* output) {
    output_scales.erase(output);
    refresh_scale();
}

void WaylandSurfaceState::on_output_scale(wl_output* output, int32_t scale) {
    const auto it = output_scales.find(output);
    if (it == output_scales.end()) return;
    it->second = std::max(1, scale);
    refresh_scale();
}

void WaylandSurfaceState::on_output_removed(wl_output* output) {
    if (output_scales.erase(output) > 0) refresh_scale();
}

void WaylandSurfaceState::refresh_scale() {
    if (!ready) return;
    // A scale change is normally followed by an xdg_surface.configure in the
    // same event batch. Applying the new DPI immediately would grow the grid
    // from the old logical size, and the following configure (a smaller window)
    // would then drop the top rows -- losing existing terminal output. Defer
    // the font/grid update so the configure can do it once with final geometry.
    if (pending_scale_refresh_) return;
    auto* loop = display ? display->loop() : nullptr;
    if (!loop) {
        apply_scale_refresh();
        return;
    }
    pending_scale_refresh_ = true;
    loop->set_scoped_timer(
        reinterpret_cast<uintptr_t>(this), IEventLoop::TimerId::FrameCoalesce, 2,
        [this] {
            pending_scale_refresh_ = false;
            apply_scale_refresh();
        });
}

void WaylandSurfaceState::apply_scale_refresh() {
    if (!ready) return;
    if (!update_scale_geometry()) return;
    if (resize_cb) {
        resize_cb(pixel_width_, pixel_height_, scale_);
        if (!frame_cb && frame_ready_cb) frame_ready_cb();
    } else {
        request_frame();
    }
}

bool WaylandSurfaceState::update_scale_geometry() {
    if (logical_width <= 0 || logical_height <= 0) {
        logical_width = 640;
        logical_height = 480;
    }

    double target_scale = 1.0;
    if (fractional_scale_ > 0.0) {
        target_scale = fractional_scale_;
    } else if (preferred_buffer_scale_ > 0) {
        target_scale = preferred_buffer_scale_;
    } else {
        int output_scale_max = 1;
        for (const auto& [output, scale] : output_scales) {
            (void)output;
            output_scale_max = std::max(output_scale_max, scale);
        }
        target_scale = output_scale_max;
    }
    target_scale = std::max(1.0, target_scale);

    int new_pixel_width = 0;
    int new_pixel_height = 0;
    double effective_scale = target_scale;

    if (viewport) {
        wl_surface_set_buffer_scale(surface, 1);
        wp_viewport_set_destination(viewport, logical_width, logical_height);
        new_pixel_width = std::max(1, static_cast<int>(
            std::lround(logical_width * target_scale)));
        new_pixel_height = std::max(1, static_cast<int>(
            std::lround(logical_height * target_scale)));
    } else {
        const int int_scale = std::max(1, static_cast<int>(std::ceil(target_scale)));
        effective_scale = int_scale;
        wl_surface_set_buffer_scale(surface, int_scale);
        new_pixel_width = std::max(1, logical_width * int_scale);
        new_pixel_height = std::max(1, logical_height * int_scale);
    }

    const bool changed =
        new_pixel_width != pixel_width_ || new_pixel_height != pixel_height_ ||
        effective_scale != scale_;
    pixel_width_ = new_pixel_width;
    pixel_height_ = new_pixel_height;
    scale_ = effective_scale;
    // Even when the geometry is unchanged, the pool may not have been sized
    // yet: the pre-configure resize() only stores the requested size.
    buffers.resize(pixel_width_, pixel_height_);
    buffers.set_opaque(!transparent);
    return changed;
}

void WaylandSurfaceState::apply_decorations() {
    if (!toplevel) return;
    const bool want_server_side =
        requested_decorations == WindowDecorations::Full &&
        display->decoration_manager() != nullptr;

    if (!display->decoration_manager()) {
        decorations = WindowDecorations::None;
        return;
    }

    if (!decoration) {
        decoration = zxdg_decoration_manager_v1_get_toplevel_decoration(
            display->decoration_manager(), toplevel);
        if (decoration) {
            zxdg_toplevel_decoration_v1_add_listener(
                decoration, &kDecorationListener, this);
        }
    }
    if (!decoration) {
        decorations = WindowDecorations::None;
        return;
    }

    if (want_server_side) {
        zxdg_toplevel_decoration_v1_set_mode(
            decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
        decorations = WindowDecorations::Full;
        return;
    }

    // No CSD: ask for client-side decorations (which we intentionally do not
    // draw) so compositors drop their server-side titlebar too.
    zxdg_toplevel_decoration_v1_set_mode(
        decoration, ZXDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    decorations = WindowDecorations::None;
}

void WaylandSurfaceState::apply_startup_mode() {
    if (!toplevel) return;
    switch (startup_mode) {
        case WindowStartupMode::Windowed:
            break;
        case WindowStartupMode::Maximized:
            xdg_toplevel_set_maximized(toplevel);
            break;
        case WindowStartupMode::Fullscreen:
        case WindowStartupMode::SimpleFullscreen:
            xdg_toplevel_set_fullscreen(toplevel, nullptr);
            break;
    }
}

void WaylandSurfaceState::on_key_event(const input::KeyEvent& event) {
    const char32_t base = event.base_codepoint != 0
        ? event.base_codepoint
        : event.codepoint;
    const bool is_press = event.action == input::KeyAction::Press;

    // Shortcut presses and their releases are consumed by the window. In
    // particular Ctrl+Shift+Q must not trigger the activity hook: that would
    // immediately disarm the quit confirmation and make the second press
    // ask for confirmation all over again.
    if (event.mods.ctrl && event.mods.shift && paste_cb &&
        (base == U'v' || base == U'V')) {
        if (is_press) {
            if (activity_cb) activity_cb();
            request_clipboard_paste();
        }
        return;
    }
    if (event.mods.ctrl && event.mods.shift && quit_request_cb &&
        (base == U'q' || base == U'Q')) {
        if (is_press) quit_request_cb();
        return;
    }
    if (event.mods.ctrl && event.mods.shift && new_window_cb &&
        (base == U'n' || base == U'N')) {
        if (is_press) {
            if (activity_cb) activity_cb();
            new_window_cb();
        }
        return;
    }
    if (event.mods.ctrl && !event.mods.alt && !event.mods.meta && zoom_cb) {
        const bool zoom_in = base == U'=' || base == U'+' ||
            event.codepoint == U'+' || event.codepoint == U'=';
        const bool zoom_out = base == U'-' || event.codepoint == U'-';
        const bool zoom_reset = base == U'0' || event.codepoint == U'0';
        if (zoom_in || zoom_out || zoom_reset) {
            if (is_press) {
                if (activity_cb) activity_cb();
                zoom_cb(zoom_in
                    ? WaylandSurface::ZoomAction::In
                    : zoom_out
                        ? WaylandSurface::ZoomAction::Out
                        : WaylandSurface::ZoomAction::Reset);
            }
            return;
        }
    }

    // Key releases are not user activity: releasing the Q of a quit chord
    // must not disarm the confirmation we just armed on its press.
    if (activity_cb && event.action != input::KeyAction::Release) activity_cb();
    if (key_cb) key_cb(event);
}

void WaylandSurfaceState::on_mouse_event(const input::MouseEvent& event) {
    if (activity_cb) activity_cb();
    if (event.button == input::MouseButton::Middle &&
        event.action == input::MouseAction::Press && paste_cb &&
        !(mouse_reporting_provider && mouse_reporting_provider())) {
        request_primary_paste();
        return;
    }
    if (mouse_cb) mouse_cb(event);
}

void WaylandSurfaceState::request_clipboard_paste() {
    if (!display) return;
    const std::weak_ptr<LifeToken> weak = life;
    display->request_clipboard_paste([this, weak](std::string_view text) {
        const auto token = weak.lock();
        if (!token || !token->alive) return;
        if (paste_cb) paste_cb(text);
    });
}

void WaylandSurfaceState::request_primary_paste() {
    if (!display) return;
    const std::weak_ptr<LifeToken> weak = life;
    display->request_primary_paste([this, weak](std::string_view text) {
        const auto token = weak.lock();
        if (!token || !token->alive) return;
        if (paste_cb) paste_cb(text);
    });
}

WaylandSurface::WaylandSurface(
    WaylandDisplay& display,
    int width,
    int height,
    double scale
) : impl_(std::make_unique<WaylandSurfaceState>(display, width, height, scale)) {
    if (impl_->valid()) display.register_surface(impl_->surface, this);
}

WaylandSurface::~WaylandSurface() = default;

void WaylandSurface::resize(int pixel_width, int pixel_height, double scale) {
    impl_->resize(pixel_width, pixel_height, scale);
}

pixman_image_t* WaylandSurface::get_back_buffer() {
    return impl_->get_back_buffer(false);
}

pixman_image_t* WaylandSurface::get_back_buffer_for_frame(bool full_redraw) {
    return impl_->get_back_buffer(full_redraw);
}

pixman_image_t* WaylandSurface::get_back_buffer_for_frame(
    bool full_redraw, const util::PixmanRegion* overwrite_region
) {
    return impl_->get_back_buffer(full_redraw, overwrite_region);
}

pixman_image_t* WaylandSurface::displayed_buffer() const noexcept {
    return impl_->displayed_buffer();
}

bool WaylandSurface::is_ready() const noexcept { return impl_->ready; }

void WaylandSurface::present(const util::PixmanRegion& damage) {
    impl_->present(damage);
    if (impl_->cursor_rect_provider && impl_->display) {
        impl_->display->update_ime_cursor_rect(
            *this, impl_->cursor_rect_provider());
    }
}

bool WaylandSurface::request_frame() { return impl_->request_frame(); }

bool WaylandSurface::frame_in_flight() const noexcept {
    return impl_->frame_cb != nullptr;
}

int WaylandSurface::pixel_width() const noexcept { return impl_->pixel_width_; }
int WaylandSurface::pixel_height() const noexcept { return impl_->pixel_height_; }
double WaylandSurface::scale() const noexcept { return impl_->scale_; }

void WaylandSurface::set_title(const std::string& title) {
    impl_->title = title;
    if (impl_->toplevel) {
        xdg_toplevel_set_title(impl_->toplevel, impl_->title.c_str());
    }
}

void WaylandSurface::set_transparent(bool transparent) {
    if (impl_->transparent == transparent) return;
    impl_->transparent = transparent;
    impl_->buffers.set_opaque(!transparent);
}

void WaylandSurface::set_decorations(WindowDecorations decorations) {
    impl_->requested_decorations = decorations;
    impl_->apply_decorations();
}

WindowDecorations WaylandSurface::decorations() const noexcept {
    return impl_->decorations;
}

void WaylandSurface::set_cursor_shape(MouseCursorShape shape) {
    impl_->cursor_shape = shape;
    if (impl_->display) impl_->display->update_cursor(*this, shape);
}

MouseCursorShape WaylandSurface::cursor_shape() const noexcept {
    return impl_->cursor_shape;
}

void WaylandSurface::set_startup_mode(WindowStartupMode mode) noexcept {
    impl_->startup_mode = mode;
}

void WaylandSurface::set_app_id(std::string app_id) {
    impl_->app_id = std::move(app_id);
    if (impl_->toplevel && !impl_->app_id.empty()) {
        xdg_toplevel_set_app_id(impl_->toplevel, impl_->app_id.c_str());
    }
}

void WaylandSurface::show_window(const std::string& title) {
    if (!impl_->valid() || impl_->shown) return;
    impl_->shown = true;
    set_title(title);
    if (!impl_->app_id.empty()) {
        xdg_toplevel_set_app_id(impl_->toplevel, impl_->app_id.c_str());
    }
    impl_->apply_decorations();
    impl_->apply_startup_mode();
    // Initial commit without a buffer triggers the first xdg_surface.configure.
    wl_surface_commit(impl_->surface);
    impl_->display->flush();
}

void WaylandSurface::focus_window() {
    // xdg_activation_v1 is deferred to Phase 3. Keyboard focus follows the
    // compositor's pointer/keyboard enter events.
}

void WaylandSurface::set_key_callback(KeyCallback cb) {
    impl_->key_cb = std::move(cb);
}
void WaylandSurface::set_text_commit_callback(TextCommitCallback cb) {
    impl_->text_commit_cb = std::move(cb);
}
void WaylandSurface::set_preedit_callback(PreeditCallback cb) {
    impl_->preedit_cb = std::move(cb);
}
void WaylandSurface::set_paste_callback(PasteCallback cb) {
    impl_->paste_cb = std::move(cb);
}
void WaylandSurface::set_mouse_callback(MouseCallback cb) {
    impl_->mouse_cb = std::move(cb);
}
void WaylandSurface::set_resize_callback(ResizeCallback cb) {
    impl_->resize_cb = std::move(cb);
}
void WaylandSurface::set_close_callback(CloseCallback cb) {
    impl_->close_cb = std::move(cb);
}
void WaylandSurface::set_frame_ready_callback(FrameReadyCallback cb) {
    impl_->frame_ready_cb = std::move(cb);
}
void WaylandSurface::set_focus_callback(FocusCallback cb) {
    impl_->focus_cb = std::move(cb);
}
void WaylandSurface::set_cursor_rect_provider(CursorRectProvider cb) {
    impl_->cursor_rect_provider = std::move(cb);
}
void WaylandSurface::set_mouse_reporting_provider(MouseReportingProvider cb) {
    impl_->mouse_reporting_provider = std::move(cb);
}
WaylandSurface::CursorRect WaylandSurface::cursor_rect() const noexcept {
    return impl_->cursor_rect_provider ? impl_->cursor_rect_provider()
                                       : CursorRect{};
}
void WaylandSurface::on_text_commit(std::string_view text) {
    if (impl_->text_commit_cb) impl_->text_commit_cb(text);
}
void WaylandSurface::on_preedit(
    std::string_view text,
    size_t sel_start,
    size_t sel_end
) {
    if (impl_->preedit_cb) impl_->preedit_cb(text, sel_start, sel_end);
}
void WaylandSurface::set_quit_request_callback(std::function<void()> cb) {
    impl_->quit_request_cb = std::move(cb);
}
void WaylandSurface::set_new_window_callback(std::function<void()> cb) {
    impl_->new_window_cb = std::move(cb);
}
void WaylandSurface::set_activity_callback(std::function<void()> cb) {
    impl_->activity_cb = std::move(cb);
}
void WaylandSurface::set_zoom_callback(std::function<void(ZoomAction)> cb) {
    impl_->zoom_cb = std::move(cb);
}

void WaylandSurface::on_key_event(const input::KeyEvent& event) {
    impl_->on_key_event(event);
}
void WaylandSurface::on_mouse_event(const input::MouseEvent& event) {
    impl_->on_mouse_event(event);
}
void WaylandSurface::on_user_activity() {
    if (impl_->activity_cb) impl_->activity_cb();
}
void WaylandSurface::on_output_scale(wl_output* output, int32_t output_scale) {
    impl_->on_output_scale(output, output_scale);
}
void WaylandSurface::on_output_removed(wl_output* output) {
    impl_->on_output_removed(output);
}

bool WaylandSurface::valid() const noexcept { return impl_->valid(); }
wl_surface* WaylandSurface::surface() const noexcept { return impl_->surface; }

void WaylandSurface::open_url(std::string_view url) {
    if (!is_safe_external_url(url)) return;
    spawn_detached("xdg-open", {std::string(url)});
}

void WaylandSurface::send_notification(
    std::string_view title,
    std::string_view body
) {
    if (title.empty() && body.empty()) return;
    spawn_detached(
        "notify-send",
        {"--app-name=Gritty", "--", std::string(title), std::string(body)});
}

void WaylandSurface::ring_bell() {
    auto& state = *impl_;
    if (state.focused || !state.display || !state.surface) return;
    auto* activation = state.display->activation();
    auto* seat = state.display->seat();
    if (!activation || !seat || state.display->last_serial() == 0) return;

    if (state.activation_token) {
        xdg_activation_token_v1_destroy(state.activation_token);
        state.activation_token = nullptr;
    }
    state.activation_token =
        xdg_activation_v1_get_activation_token(activation);
    if (!state.activation_token) return;
    xdg_activation_token_v1_add_listener(
        state.activation_token, &kActivationTokenListener, &state);
    xdg_activation_token_v1_set_surface(
        state.activation_token, state.surface);
    xdg_activation_token_v1_set_serial(
        state.activation_token, state.display->last_serial(), seat);
    xdg_activation_token_v1_commit(state.activation_token);
    state.display->flush();
}

} // namespace gritty::platform::wayland
