// The memfd/mkostemp fallback below uses glibc's GNU extensions.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

// Wayland shm buffer layout and release lifecycle adapted from:
// gobijan/foot-macos, commit 41e4fc0764312ca75b15029a2d316f302d8c33d4,
// macos/shm.c, itself derived from foot's shm.c. Copyright (c) 2019 Daniel
// Eklöf. MIT license: third-party/foot-LICENSE.txt. Rendering remains entirely
// on the CPU and the local Pixman format never changes.
#include "platform/linux/shm_pool.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-client.h>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace gritty::platform::wayland {
namespace {

// wl_shm_pool sizes are int32_t, and Pixman strides are int. Stay below both
// limits so a bogus geometry cannot trigger a huge sparse mmap or memset.
constexpr size_t kMaxBufferBytes = 0x7fffffffull;

struct Statistics {
    std::atomic_size_t bytes{0};
    std::atomic_size_t peak{0};
    std::atomic_size_t frames{0};
};

// Shared with Storage objects, which may outlive the pool through a retained
// Pixman reference. ~Impl() flips alive and drops the callback before the pool
// is gone, so a late release never dereferences a destroyed WaylandSurface.
struct ReleaseHook {
    std::atomic<bool> alive{true};
    std::function<void()> callback;
};

// Owned by the Pixman image's destroy callback, so a raw pixman_image_ref()
// keeps both the mapping and the wl_buffer alive past resize and pool
// destruction. busy is updated by the wl_buffer.release event.
struct Storage {
    void* data{nullptr};
    size_t bytes{0};
    wl_buffer* buffer{nullptr};
    std::shared_ptr<Statistics> statistics;
    std::shared_ptr<ReleaseHook> release_hook;
    std::atomic<bool> busy{false};
    bool opaque{false};

    Storage(void* pixels, size_t length, std::shared_ptr<Statistics> stats,
            std::shared_ptr<ReleaseHook> hook, bool is_opaque)
        : data(pixels), bytes(length), statistics(std::move(stats)),
          release_hook(std::move(hook)), opaque(is_opaque) {
        const size_t live =
            statistics->bytes.fetch_add(bytes, std::memory_order_relaxed) + bytes;
        statistics->frames.fetch_add(1, std::memory_order_relaxed);
        size_t peak = statistics->peak.load(std::memory_order_relaxed);
        while (live > peak &&
               !statistics->peak.compare_exchange_weak(
                   peak, live, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    }

    Storage(const Storage&) = delete;
    Storage& operator=(const Storage&) = delete;

    ~Storage() {
        if (buffer) {
            wl_buffer_destroy(buffer);
            buffer = nullptr;
        }
        if (data) {
            ::munmap(data, bytes);
            data = nullptr;
        }
        statistics->bytes.fetch_sub(bytes, std::memory_order_relaxed);
        statistics->frames.fetch_sub(1, std::memory_order_relaxed);
    }
};

void buffer_release(void* data, wl_buffer* /*buffer*/) noexcept {
    auto* storage = static_cast<Storage*>(data);
    storage->busy.store(false, std::memory_order_relaxed);

    // Copy the callback: it may tear down the pool (and therefore Storage)
    // while we are still inside this listener.
    const std::shared_ptr<ReleaseHook> hook = storage->release_hook;
    if (!hook || !hook->alive.load(std::memory_order_relaxed)) return;
    const std::function<void()> callback = hook->callback;
    if (callback) callback();
}

const wl_buffer_listener kBufferListener = {
    .release = &buffer_release,
};

int create_shm_file(size_t size) noexcept {
    int fd = ::memfd_create("gritty-shm", MFD_CLOEXEC);
    if (fd < 0) {
        // Kernels without memfd_create, or a sandbox that rejects it.
        const char* runtime = std::getenv("XDG_RUNTIME_DIR");
        std::string path = (runtime && *runtime) ? runtime : "/tmp";
        if (path.empty() || path.back() != '/') path.push_back('/');
        path += "gritty-shm-XXXXXX";
        fd = ::mkostemp(path.data(), O_CLOEXEC);
        if (fd < 0) return -1;
        ::unlink(path.c_str());
    }
    if (::ftruncate(fd, static_cast<off_t>(size)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

struct Frame {
    util::PixmanImage pixels;
    Storage* storage{nullptr}; // Owned by the Pixman destroy callback.
    bool attached{false};
    size_t serial{0};
    util::PixmanRegion stale; // Differences from the latest presented frame.

    [[nodiscard]] bool matches(
        int width,
        int height,
        bool is_opaque,
        bool has_shm
    ) const noexcept {
        return pixels.valid() && storage && pixels.width() == width &&
               pixels.height() == height && storage->opaque == is_opaque &&
               (storage->buffer != nullptr) == has_shm;
    }

    [[nodiscard]] bool available() const noexcept {
        return storage && !attached &&
               !storage->busy.load(std::memory_order_relaxed);
    }
};

} // namespace

struct ShmBufferPool::Impl {
    // Two buffers normally alternate. Allow one more for compositor lag or
    // resize, then apply backpressure instead of allocating without a bound.
    static constexpr size_t max_frames = 3;

    wl_shm* shm{nullptr};
    int width{0};
    int height{0};
    bool opaque{false};
    size_t allocations{0};
    size_t blocked{0};
    size_t serial{0};
    size_t copied{0};
    bool drawing{false};
    bool prepared{false};
    std::shared_ptr<Statistics> statistics{std::make_shared<Statistics>()};
    std::shared_ptr<ReleaseHook> release_hook{std::make_shared<ReleaseHook>()};
    std::vector<std::shared_ptr<Frame>> frames;
    std::shared_ptr<Frame> current;
    std::shared_ptr<Frame> displayed;

    Impl() { frames.reserve(max_frames); }
    ~Impl() {
        if (release_hook) {
            release_hook->alive.store(false, std::memory_order_relaxed);
            release_hook->callback = {};
        }
    }

    void notify_release() {
        const std::shared_ptr<ReleaseHook> hook = release_hook;
        if (!hook || !hook->alive.load(std::memory_order_relaxed)) return;
        const std::function<void()> callback = hook->callback;
        if (callback) callback();
    }

    void prune(bool idle) {
        std::erase_if(frames, [&](const auto& frame) {
            return frame != current && frame != displayed && frame->available() &&
                (idle || !frame->matches(width, height, opaque, shm != nullptr));
        });
    }

    std::shared_ptr<Frame> allocate() {
        if (width <= 0 || height <= 0 || frames.size() >= max_frames) return {};

        const size_t pixels_wide = static_cast<size_t>(width);
        if (pixels_wide > static_cast<size_t>(std::numeric_limits<int>::max()) / 4) {
            return {};
        }
        const size_t stride = ((pixels_wide * 4) + 63) & ~static_cast<size_t>(63);
        if (static_cast<size_t>(height) >
            std::numeric_limits<size_t>::max() / stride) {
            return {};
        }
        const size_t bytes = stride * static_cast<size_t>(height);
        if (stride > static_cast<size_t>(std::numeric_limits<int>::max()) ||
            bytes > kMaxBufferBytes) {
            return {};
        }

        const bool has_shm = shm != nullptr;
        const bool has_baseline =
            displayed && displayed->matches(width, height, opaque, has_shm);

        util::UniqueFd fd(create_shm_file(bytes));
        if (!fd.valid()) return {};

        void* data = ::mmap(
            nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd.get(), 0);
        if (data == MAP_FAILED) return {};

        auto storage = std::make_unique<Storage>(
            data, bytes, statistics, release_hook, opaque);

        if (has_shm) {
            wl_shm_pool* pool = wl_shm_create_pool(
                shm, fd.get(), static_cast<int32_t>(bytes));
            if (!pool) return {};
            wl_buffer* buffer = wl_shm_pool_create_buffer(
                pool, 0, width, height, static_cast<int32_t>(stride),
                opaque ? WL_SHM_FORMAT_XRGB8888 : WL_SHM_FORMAT_ARGB8888);
            if (!buffer) {
                wl_shm_pool_destroy(pool);
                return {};
            }
            if (wl_buffer_add_listener(buffer, &kBufferListener, storage.get()) != 0) {
                wl_buffer_destroy(buffer);
                wl_shm_pool_destroy(pool);
                return {};
            }
            storage->buffer = buffer;
            wl_shm_pool_destroy(pool);
        }
        // The compositor received its own reference through wl_shm_pool.
        fd.reset();

        if (!has_baseline) {
            std::memset(data, 0, bytes);
        }

        auto frame = std::make_shared<Frame>();
        frame->stale.union_rect(
            0, 0, static_cast<unsigned>(width), static_cast<unsigned>(height));

        auto* image = pixman_image_create_bits_no_clear(
            PIXMAN_a8r8g8b8, width, height, static_cast<uint32_t*>(data),
            static_cast<int>(stride));
        if (!image) return {};

        frame->storage = storage.get();
        // A retained raw Pixman reference must keep its mapping and wl_buffer
        // alive across resize and even pool destruction.
        pixman_image_set_destroy_function(
            image,
            [](pixman_image_t*, void* owned) {
                delete static_cast<Storage*>(owned);
            },
            storage.release());
        frame->pixels.reset(image);

        ++allocations;
        frames.push_back(frame);
        return frame;
    }
};

ShmBufferPool::ShmBufferPool(wl_shm* shm) : impl_(std::make_unique<Impl>()) {
    impl_->shm = shm;
}

ShmBufferPool::~ShmBufferPool() = default;

void ShmBufferPool::set_shm(wl_shm* shm) noexcept {
    auto& p = *impl_;
    if (p.shm == shm) return;
    p.shm = shm;
    p.drawing = false;
    p.prepared = false;
    p.current.reset();
    // Frames from the previous transport cannot be presented. The displayed
    // one may still be read by the compositor, so drop only released frames
    // and forget the baseline when its transport no longer matches.
    p.prune(true);
    if (p.displayed &&
        !p.displayed->matches(p.width, p.height, p.opaque, shm != nullptr)) {
        p.displayed->attached = false;
        p.displayed.reset();
        p.prune(true);
    }
}

void ShmBufferPool::set_release_callback(std::function<void()> cb) {
    impl_->release_hook->callback = std::move(cb);
}

void ShmBufferPool::set_opaque(bool opaque) {
    auto& p = *impl_;
    if (p.opaque == opaque) return;
    p.opaque = opaque;
    p.drawing = false;
    p.prepared = false;
    p.current.reset();
    p.prune(true);
    if (p.width > 0 && p.height > 0) {
        if (auto next = p.allocate()) p.current = std::move(next);
    }
}

bool ShmBufferPool::opaque() const noexcept { return impl_->opaque; }

void ShmBufferPool::resize(int width, int height) {
    auto& p = *impl_;
    if (width == p.width && height == p.height) return;
    p.width = width;
    p.height = height;
    // The currently committed buffer is replaced only after a complete frame
    // has been drawn into the new geometry; the old one stays attached until
    // the compositor releases it.
    p.drawing = false;
    p.prepared = false;
    p.current.reset();
    p.prune(true);
    if (width <= 0 || height <= 0) return;
    if (auto next = p.allocate()) p.current = std::move(next);
}

bool ShmBufferPool::valid() const noexcept {
    const auto& p = *impl_;
    return p.current &&
           p.current->matches(p.width, p.height, p.opaque, p.shm != nullptr);
}

const util::PixmanImage& ShmBufferPool::image() const noexcept {
    static const util::PixmanImage empty;
    return impl_->current ? impl_->current->pixels : empty;
}

pixman_image_t* ShmBufferPool::get_back_buffer(
    bool skip_baseline_copy,
    const util::PixmanRegion* overwrite_region
) {
    auto& p = *impl_;
    p.prune(false);
    if (p.drawing && valid()) return p.current->pixels.get();
    if (p.prepared || p.width <= 0 || p.height <= 0) return nullptr;

    const bool has_shm = p.shm != nullptr;
    const std::shared_ptr<Frame>* best = nullptr;
    for (const auto& frame : p.frames) {
        if (frame->matches(p.width, p.height, p.opaque, has_shm) &&
            frame->available() &&
            (!best || frame->serial > (*best)->serial)) {
            best = &frame;
        }
    }

    std::shared_ptr<Frame> next = best ? *best : p.allocate();
    if (!next) {
        ++p.blocked;
        return nullptr;
    }

    // foot's reapply_old_damage: repair the selected buffer to the previously
    // presented baseline BEFORE CpuRenderer applies any scroll memmoves. Each
    // buffer accumulates all missed damage, not only the previous commit, so
    // a delayed third buffer cannot resurrect old cursor/text/image pixels.
    if (!skip_baseline_copy && p.displayed &&
        p.displayed->matches(p.width, p.height, p.opaque, has_shm)) {
        util::PixmanRegion filtered;
        const pixman_region32_t* repair_region = next->stale.get();
        if (overwrite_region != nullptr && !overwrite_region->empty()) {
            pixman_region32_subtract(
                filtered.get(),
                const_cast<pixman_region32_t*>(next->stale.get()),
                const_cast<pixman_region32_t*>(overwrite_region->get()));
            repair_region = filtered.get();
        }
        int count = 0;
        const auto* boxes = pixman_region32_rectangles(
            const_cast<pixman_region32_t*>(repair_region), &count);
        for (int i = 0; i < count; ++i) {
            const auto& box = boxes[i];
            if (box.y2 <= box.y1 || box.x2 <= box.x1) continue;
            if (box.x1 == 0 && box.x2 == p.width &&
                next->pixels.stride() == p.displayed->pixels.stride()) {
                // Full-width rectangles have no inter-row padding to preserve:
                // copy the whole band in one call (stride * (rows - 1) + row_bytes).
                const size_t stride = static_cast<size_t>(next->pixels.stride());
                const size_t row_bytes = static_cast<size_t>(box.x2 - box.x1) * 4;
                const size_t rows = static_cast<size_t>(box.y2 - box.y1);
                const size_t span_bytes = (rows - 1) * stride + row_bytes;
                const size_t offset = static_cast<size_t>(box.y1) * stride;
                auto* dst = reinterpret_cast<uint8_t*>(next->pixels.data()) + offset;
                const auto* src =
                    reinterpret_cast<const uint8_t*>(p.displayed->pixels.data()) + offset;
                std::memcpy(dst, src, span_bytes);
                p.copied += span_bytes;
                continue;
            }
            const size_t bytes = static_cast<size_t>(box.x2 - box.x1) * 4;
            for (int y = box.y1; y < box.y2; ++y) {
                auto* dst = reinterpret_cast<uint8_t*>(next->pixels.data()) +
                    static_cast<size_t>(y) * next->pixels.stride() +
                    static_cast<size_t>(box.x1) * 4;
                const auto* src = reinterpret_cast<const uint8_t*>(
                    p.displayed->pixels.data()) +
                    static_cast<size_t>(y) * p.displayed->pixels.stride() +
                    static_cast<size_t>(box.x1) * 4;
                std::memcpy(dst, src, bytes);
                p.copied += bytes;
            }
        }
    }
    next->stale.clear();
    p.current = std::move(next);
    p.drawing = true;
    // During rendering only purge obsolete geometry. Same-size frames stay in
    // the pool up to max_frames, so compositor lag does not destroy/recreate a
    // full-window buffer. Idle trim handles long-term reclamation.
    p.prune(false);
    return p.current->pixels.get();
}

wl_buffer* ShmBufferPool::prepare_present() {
    auto& p = *impl_;
    if (!valid() || !p.drawing) return nullptr;

    p.current->attached = true;
    p.current->storage->busy.store(true, std::memory_order_relaxed);
    p.drawing = false;
    p.prepared = true;
    return p.shm ? p.current->storage->buffer : nullptr;
}

void ShmBufferPool::did_present(const util::PixmanRegion* damage) {
    auto& p = *impl_;
    if (!p.prepared || !p.current) return;
    p.prepared = false;

    if (p.displayed && p.displayed != p.current) p.displayed->attached = false;
    p.displayed = p.current;
    p.displayed->serial = ++p.serial;

    const bool has_shm = p.shm != nullptr;
    for (const auto& frame : p.frames) {
        if (frame == p.displayed || !frame->matches(p.width, p.height, p.opaque, has_shm)) {
            continue;
        }
        if (!damage ||
            !pixman_region32_union(frame->stale.get(), frame->stale.get(),
                const_cast<pixman_region32_t*>(damage->get()))) {
            frame->stale.clear();
            frame->stale.union_rect(
                0, 0, static_cast<unsigned>(p.width), static_cast<unsigned>(p.height));
        }
        // Clip caller damage and bound region complexity/storage under long
        // backpressure. Falling back to a full copy never drops baseline ink.
        if (!pixman_region32_intersect_rect(frame->stale.get(), frame->stale.get(),
                0, 0, p.width, p.height) ||
            pixman_region32_n_rects(frame->stale.get()) > 64) {
            frame->stale.clear();
            frame->stale.union_rect(
                0, 0, static_cast<unsigned>(p.width), static_cast<unsigned>(p.height));
        }
    }
    p.prune(false);
}

void ShmBufferPool::on_buffer_release(wl_buffer* buffer) {
    if (!buffer) return;
    bool cleared = false;
    for (const auto& frame : impl_->frames) {
        if (frame->storage && frame->storage->buffer == buffer) {
            if (frame->storage->busy.exchange(false, std::memory_order_relaxed)) {
                cleared = true;
            }
        }
    }
    if (cleared) impl_->notify_release();
}

void ShmBufferPool::release_all_for_test() {
    bool cleared = false;
    for (const auto& frame : impl_->frames) {
        if (frame->storage &&
            frame->storage->busy.exchange(false, std::memory_order_relaxed)) {
            cleared = true;
        }
    }
    if (cleared) impl_->notify_release();
}

void ShmBufferPool::detach_displayed() {
    if (impl_->displayed) impl_->displayed->attached = false;
    impl_->displayed.reset();
    impl_->prune(true);
}

void ShmBufferPool::release_spare_buffers() { impl_->prune(true); }

pixman_image_t* ShmBufferPool::displayed_image() const noexcept {
    return impl_->displayed ? impl_->displayed->pixels.get() : nullptr;
}

size_t ShmBufferPool::allocation_count() const noexcept { return impl_->allocations; }

size_t ShmBufferPool::live_bytes() const noexcept {
    return impl_->statistics->bytes.load(std::memory_order_relaxed);
}

size_t ShmBufferPool::peak_bytes() const noexcept {
    return impl_->statistics->peak.load(std::memory_order_relaxed);
}

size_t ShmBufferPool::live_frames() const noexcept {
    return impl_->statistics->frames.load(std::memory_order_relaxed);
}

size_t ShmBufferPool::blocked_acquisitions() const noexcept { return impl_->blocked; }

size_t ShmBufferPool::copied_bytes() const noexcept { return impl_->copied; }

bool ShmBufferPool::has_pending_releases() const noexcept {
    return std::any_of(
        impl_->frames.begin(), impl_->frames.end(), [&](const auto& frame) {
            return frame != impl_->current && frame != impl_->displayed;
        });
}

} // namespace gritty::platform::wayland
