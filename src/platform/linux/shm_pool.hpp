#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <pixman.h>

#include "util/raii.hpp"

struct wl_shm;
struct wl_buffer;

namespace gritty::platform::wayland {

// Wayland wl_shm buffer chain. Adapted from foot's shm.c (MIT); see
// third-party/foot-LICENSE.txt. Rendering stays entirely on the CPU.
//
// Like foot, never draw into a buffer that is attached to the surface or still
// owned by the compositor. Released buffers are reused with the previously
// presented pixels restored first, so damage repair and scroll memmoves never
// resurrect stale ink. At most three buffers are kept; if all are busy the
// caller gets nullptr and retries without dropping pending damage.
//
// The local Pixman image always stays PIXMAN_a8r8g8b8. Only the wl_buffer
// format changes between XRGB8888 and ARGB8888, which keeps every renderer
// fast path active while letting the compositor ignore the alpha channel for
// opaque windows.
class ShmBufferPool final {
public:
    explicit ShmBufferPool(wl_shm* shm = nullptr);
    ~ShmBufferPool();
    ShmBufferPool(const ShmBufferPool&) = delete;
    ShmBufferPool& operator=(const ShmBufferPool&) = delete;

    void set_shm(wl_shm* shm) noexcept;
    // Invoked after a wl_buffer release (or the headless test hook) clears a
    // busy flag. Lets WaylandSurface retry rendering after backpressure.
    void set_release_callback(std::function<void()> cb);
    void set_opaque(bool opaque);
    [[nodiscard]] bool opaque() const noexcept;

    void resize(int width, int height);
    pixman_image_t* get_back_buffer(
        bool skip_baseline_copy = false,
        const util::PixmanRegion* overwrite_region = nullptr);
    [[nodiscard]] pixman_image_t* displayed_image() const noexcept;
    // Marks the current frame attached/busy and returns its wl_buffer. Returns
    // nullptr in headless mode (shm == nullptr) while still advancing the pool
    // state so tests exercise the same backpressure rules.
    wl_buffer* prepare_present();
    void did_present(const util::PixmanRegion* damage = nullptr);
    void on_buffer_release(wl_buffer* buffer);
    // Headless test hook: simulates compositor release events when no wl_shm
    // connection exists. Clears the busy flag; the currently attached frame
    // stays unavailable until a newer frame supersedes it.
    void release_all_for_test();
    void detach_displayed();
    void release_spare_buffers();

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] const util::PixmanImage& image() const noexcept;
    [[nodiscard]] size_t allocation_count() const noexcept;
    [[nodiscard]] size_t live_bytes() const noexcept;
    [[nodiscard]] size_t peak_bytes() const noexcept;
    [[nodiscard]] size_t live_frames() const noexcept;
    [[nodiscard]] size_t blocked_acquisitions() const noexcept;
    [[nodiscard]] size_t copied_bytes() const noexcept;
    [[nodiscard]] bool has_pending_releases() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gritty::platform::wayland
