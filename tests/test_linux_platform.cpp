#include <doctest/doctest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fontconfig/fontconfig.h>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <unistd.h>
#include <fcntl.h>
#include <vector>

#include "platform/linux/epoll_loop.hpp"
#include "platform/linux/fc_discovery.hpp"
#include "platform/linux/shm_pool.hpp"
#include "util/raii.hpp"

using namespace gritty::platform;
using gritty::platform::wayland::EpollRunLoop;
using gritty::platform::wayland::FontconfigFinder;
using gritty::platform::wayland::ShmBufferPool;

namespace {

int make_pipe(int fds[2]) {
    if (::pipe(fds) != 0) return -1;
    for (int i = 0; i < 2; ++i) {
        (void)::fcntl(fds[i], F_SETFD, FD_CLOEXEC);
        const int flags = ::fcntl(fds[i], F_GETFL, 0);
        (void)::fcntl(fds[i], F_SETFL, flags | O_NONBLOCK);
    }
    return 0;
}

void pump_for(EpollRunLoop& loop, int milliseconds) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    while (std::chrono::steady_clock::now() < deadline) loop.poll_once(5);
}

void fill_pixels(pixman_image_t* image, uint32_t value) {
    const int stride_px = pixman_image_get_stride(image) / 4;
    const int width = pixman_image_get_width(image);
    const int height = pixman_image_get_height(image);
    auto* data = pixman_image_get_data(image);
    for (int y = 0; y < height; ++y) {
        std::fill_n(data + static_cast<size_t>(y) * static_cast<size_t>(stride_px),
            static_cast<size_t>(width), value);
    }
}

void equal_pixels(pixman_image_t* a, pixman_image_t* b) {
    REQUIRE(pixman_image_get_width(a) == pixman_image_get_width(b));
    REQUIRE(pixman_image_get_height(a) == pixman_image_get_height(b));
    for (int y = 0; y < pixman_image_get_height(a); ++y) {
        const auto* pa = reinterpret_cast<const uint8_t*>(pixman_image_get_data(a)) +
            static_cast<size_t>(y) * pixman_image_get_stride(a);
        const auto* pb = reinterpret_cast<const uint8_t*>(pixman_image_get_data(b)) +
            static_cast<size_t>(y) * pixman_image_get_stride(b);
        REQUIRE(std::memcmp(pa, pb,
                    static_cast<size_t>(pixman_image_get_width(a)) * 4) == 0);
    }
}

void register_test_font() {
    const char* path = std::getenv("GRITTY_TEST_FONT");
    if (!path || !*path) return;
    FcConfig* config = FcConfigGetCurrent();
    if (config) {
        (void)FcConfigAppFontAddFile(
            config, reinterpret_cast<const FcChar8*>(path));
    }
}

} // namespace

TEST_CASE("EpollRunLoop watches readability and updates with EPOLL_CTL_MOD") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds) == 0);
    gritty::util::UniqueFd read_end(fds[0]);
    gritty::util::UniqueFd write_end(fds[1]);

    int hits = 0;
    uint32_t seen = 0;
    loop.add_fd(read_end.get(), IEventLoop::EventReadable,
        [&](int, uint32_t events) {
            ++hits;
            seen = events;
        });

    CHECK(loop.poll_once(20) == 0);
    REQUIRE(::write(write_end.get(), "x", 1) == 1);
    CHECK(loop.poll_once(200) >= 1);
    CHECK(hits == 1);
    CHECK((seen & IEventLoop::EventReadable) != 0);

    char byte = 0;
    REQUIRE(::read(read_end.get(), &byte, 1) == 1);
    CHECK(loop.poll_once(20) == 0);
    CHECK(hits == 1);

    // Level-triggered epoll must MOD, not ADD, an existing fd. A pipe's read
    // end is never writable, so this watch must stay silent.
    hits = 0;
    seen = 0;
    loop.add_fd(read_end.get(), IEventLoop::EventWritable,
        [&](int, uint32_t events) {
            ++hits;
            seen = events;
        });
    CHECK(loop.poll_once(20) == 0);
    CHECK(hits == 0);

    loop.add_fd(read_end.get(), IEventLoop::EventReadable,
        [&](int, uint32_t events) {
            ++hits;
            seen = events;
        });
    REQUIRE(::write(write_end.get(), "y", 1) == 1);
    CHECK(loop.poll_once(200) >= 1);
    CHECK(hits == 1);
    CHECK((seen & IEventLoop::EventReadable) != 0);

    loop.remove_fd(read_end.get());
}

TEST_CASE("EpollRunLoop reports writability") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds) == 0);
    gritty::util::UniqueFd read_end(fds[0]);
    gritty::util::UniqueFd write_end(fds[1]);

    int hits = 0;
    uint32_t seen = 0;
    loop.add_fd(write_end.get(), IEventLoop::EventWritable,
        [&](int fd, uint32_t events) {
            ++hits;
            seen = events;
            loop.remove_fd(fd);
        });
    CHECK(loop.poll_once(200) >= 1);
    CHECK(hits == 1);
    CHECK((seen & IEventLoop::EventWritable) != 0);
}

TEST_CASE("EpollRunLoop removes a watch from inside its callback") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds) == 0);
    gritty::util::UniqueFd read_end(fds[0]);
    gritty::util::UniqueFd write_end(fds[1]);

    int hits = 0;
    loop.add_fd(read_end.get(), IEventLoop::EventReadable,
        [&](int fd, uint32_t) {
            ++hits;
            loop.remove_fd(fd);
        });

    REQUIRE(::write(write_end.get(), "a", 1) == 1);
    CHECK(loop.poll_once(200) >= 1);
    CHECK(hits == 1);

    char byte = 0;
    REQUIRE(::read(read_end.get(), &byte, 1) == 1);
    REQUIRE(::write(write_end.get(), "b", 1) == 1);
    CHECK(loop.poll_once(20) == 0);
    CHECK(hits == 1);
}

TEST_CASE("EpollRunLoop wake and post callbacks run in order") {
    EpollRunLoop loop;
    loop.wake();
    CHECK(loop.poll_once(200) >= 0);

    std::vector<int> order;
    loop.post([&] { order.push_back(1); });
    loop.post([&] { order.push_back(2); });
    CHECK(loop.poll_once(200) >= 0);
    CHECK(order == std::vector<int>{1, 2});

    // Posted work drains after the fd callback that queued it, never inside.
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds) == 0);
    gritty::util::UniqueFd read_end(fds[0]);
    gritty::util::UniqueFd write_end(fds[1]);

    std::vector<int> nested;
    loop.add_fd(read_end.get(), IEventLoop::EventReadable,
        [&](int fd, uint32_t) {
            nested.push_back(1);
            loop.post([&] { nested.push_back(2); });
            loop.remove_fd(fd);
        });
    REQUIRE(::write(write_end.get(), "z", 1) == 1);
    CHECK(loop.poll_once(200) >= 1);
    CHECK(nested == std::vector<int>{1, 2});
}

TEST_CASE("EpollRunLoop keeps independent scoped timers") {
    EpollRunLoop loop;
    int default_count = 0;
    int watchdog_count = 0;
    int coalesce_count = 0;
    loop.set_timer(IEventLoop::TimerId::Default, 2, [&] { ++default_count; });
    loop.set_timer(IEventLoop::TimerId::SyncWatchdog, 3, [&] { ++watchdog_count; });
    loop.set_timer(IEventLoop::TimerId::FrameCoalesce, 4, [&] { ++coalesce_count; });
    pump_for(loop, 350);
    CHECK(default_count == 1);
    CHECK(watchdog_count == 1);
    CHECK(coalesce_count == 1);

    // Replacing one id must not cancel its siblings.
    loop.set_timer(IEventLoop::TimerId::SyncWatchdog, 0, {});
    loop.set_timer(IEventLoop::TimerId::SyncWatchdog, 2, [&] { ++watchdog_count; });
    pump_for(loop, 350);
    CHECK(watchdog_count == 2);
    CHECK(default_count == 1);
    CHECK(coalesce_count == 1);

    int owner1_hits = 0;
    int owner2_hits = 0;
    loop.set_scoped_timer(
        0x1001, IEventLoop::TimerId::FrameCoalesce, 3, [&] { ++owner1_hits; });
    loop.set_scoped_timer(
        0x2002, IEventLoop::TimerId::FrameCoalesce, 3, [&] { ++owner2_hits; });
    loop.cancel_scoped_timer(0x1001, IEventLoop::TimerId::FrameCoalesce);
    pump_for(loop, 350);
    CHECK(owner1_hits == 0);
    CHECK(owner2_hits == 1);
}

TEST_CASE("EpollRunLoop stop exits run") {
    EpollRunLoop loop;
    bool fired = false;
    std::atomic<bool> finished{false};
    loop.set_timer(IEventLoop::TimerId::FrameCoalesce, 5, [&] {
        fired = true;
        loop.stop();
    });

    // Never let a broken wake/timer path hang the whole unit-test suite.
    std::thread guard([&] {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(2000);
        while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if (!finished.load()) loop.stop();
    });
    loop.run();
    finished.store(true);
    guard.join();
    CHECK(fired);
}

TEST_CASE("FontconfigFinder resolves a readable monospace face") {
    register_test_font();
    FontconfigFinder finder;

    auto match = finder.find_font(FontPattern{.family = "monospace"});
    REQUIRE(match.has_value());
    CHECK(!match->path.empty());
    CHECK(std::filesystem::is_regular_file(match->path));
    CHECK(::access(match->path.c_str(), R_OK) == 0);

    auto chain = finder.fallback_chain(FontPattern{.family = "monospace"});
    REQUIRE(!chain.empty());
    CHECK(chain.size() <= 64);
    std::set<std::tuple<std::string, int, std::string>> seen;
    for (const auto& entry : chain) {
        CHECK(!entry.path.empty());
        CHECK(std::filesystem::is_regular_file(entry.path));
        CHECK(seen.insert(std::make_tuple(
                  entry.path, entry.face_index, entry.postscript_name)).second);
    }
}

TEST_CASE("FontconfigFinder returns valid bold and italic faces or no match") {
    register_test_font();
    FontconfigFinder finder;

    for (const bool bold : {false, true}) {
        for (const bool italic : {false, true}) {
            auto match = finder.find_font(FontPattern{
                .family = "monospace", .bold = bold, .italic = italic});
            if (match) {
                CHECK(std::filesystem::is_regular_file(match->path));
                CHECK(::access(match->path.c_str(), R_OK) == 0);
            }
        }
    }

    auto chain = finder.fallback_chain(
        FontPattern{.family = "monospace", .bold = true, .italic = true});
    CHECK(chain.size() <= 64);
}

TEST_CASE("ShmBufferPool alternates buffers and repairs only stale boxes") {
    ShmBufferPool pool;
    pool.resize(64, 64);
    REQUIRE(pool.valid());

    auto* a = pool.get_back_buffer();
    REQUIRE(a != nullptr);
    fill_pixels(a, 0xFF102030u);
    CHECK(pool.prepare_present() == nullptr);
    pool.did_present();
    pool.release_all_for_test();

    auto* b = pool.get_back_buffer();
    REQUIRE(b != nullptr);
    CHECK(b != a);
    equal_pixels(a, b);
    CHECK(pool.allocation_count() == 2);
    CHECK(pool.live_frames() == 2);

    const int stride_px = pixman_image_get_stride(b) / 4;
    pixman_image_get_data(b)[static_cast<size_t>(2) * stride_px + 5] = 0xFFABCDEFu;
    gritty::util::PixmanRegion damage(5, 2, 1, 1);
    CHECK(pool.prepare_present() == nullptr);
    pool.did_present(&damage);
    pool.release_all_for_test();

    const size_t copied = pool.copied_bytes();
    auto* reused = pool.get_back_buffer();
    REQUIRE(reused == a);
    CHECK(pool.copied_bytes() - copied == 4);
    CHECK(pixman_image_get_data(reused)[static_cast<size_t>(2) * stride_px + 5] ==
          0xFFABCDEFu);
    equal_pixels(reused, b);
    CHECK(pool.allocation_count() == 2);
}

TEST_CASE("ShmBufferPool overwrite_region skips covered baseline bytes") {
    {
        ShmBufferPool pool;
        pool.resize(8, 4);
        auto* a = pool.get_back_buffer();
        REQUIRE(a != nullptr);
        fill_pixels(a, 0xFF111111u);
        pool.prepare_present();
        pool.did_present();
        pool.release_all_for_test();

        auto* b = pool.get_back_buffer();
        REQUIRE(b != nullptr);
        fill_pixels(b, 0xFF222222u);
        pool.prepare_present();
        gritty::util::PixmanRegion full(0, 0, 8, 4);
        pool.did_present(&full);
        pool.release_all_for_test();

        const size_t copied = pool.copied_bytes();
        gritty::util::PixmanRegion overwrite(0, 0, 8, 4);
        auto* reused = pool.get_back_buffer(false, &overwrite);
        REQUIRE(reused == a);
        CHECK(pool.copied_bytes() == copied);
        CHECK(pixman_image_get_data(reused)[0] == 0xFF111111u);
    }
    {
        ShmBufferPool pool;
        pool.resize(4, 2);
        auto* a = pool.get_back_buffer();
        REQUIRE(a != nullptr);
        const int stride = pixman_image_get_stride(a) / 4;
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 4; ++x)
                pixman_image_get_data(a)[y * stride + x] = 0xA0000000u | static_cast<uint32_t>(y * 4 + x);
        pool.prepare_present();
        pool.did_present();
        pool.release_all_for_test();

        auto* b = pool.get_back_buffer();
        REQUIRE(b != nullptr);
        fill_pixels(b, 0xEEEEEEEEu);
        pool.prepare_present();
        gritty::util::PixmanRegion damage(1, 0, 2, 1);
        pool.did_present(&damage);
        pool.release_all_for_test();

        const size_t copied = pool.copied_bytes();
        gritty::util::PixmanRegion overwrite(1, 0, 1, 1);
        auto* reused = pool.get_back_buffer(false, &overwrite);
        REQUIRE(reused == a);
        CHECK(pool.copied_bytes() - copied == 4);
        const auto* data = pixman_image_get_data(reused);
        CHECK(data[0] == 0xA0000000u);
        CHECK(data[1] == 0xA0000001u);
        CHECK(data[2] == 0xEEEEEEEEu);
    }
}

TEST_CASE("ShmBufferPool skip_baseline_copy leaves copied_bytes untouched") {
    ShmBufferPool pool;
    pool.resize(32, 16);

    auto* a = pool.get_back_buffer();
    REQUIRE(a != nullptr);
    fill_pixels(a, 0xFF102030u);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();

    auto* b = pool.get_back_buffer();
    REQUIRE(b != nullptr);
    fill_pixels(b, 0xFF445566u);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();

    const size_t copied = pool.copied_bytes();
    auto* skipped = pool.get_back_buffer(true);
    REQUIRE(skipped != nullptr);
    CHECK(pool.copied_bytes() == copied);
    CHECK(pixman_image_get_data(skipped)[0] == 0xFF102030u);
}

TEST_CASE("ShmBufferPool bounds acquisitions while every buffer is busy") {
    ShmBufferPool pool;
    pool.resize(32, 16);
    for (int i = 0; i < 3; ++i) {
        auto* image = pool.get_back_buffer();
        REQUIRE(image != nullptr);
        fill_pixels(image, 0xFF000000u | static_cast<uint32_t>(i + 1));
        CHECK(pool.prepare_present() == nullptr);
        pool.did_present();
    }
    CHECK(pool.live_frames() == 3);
    CHECK(pool.allocation_count() == 3);
    CHECK(pool.has_pending_releases());

    for (int i = 0; i < 7; ++i) CHECK(pool.get_back_buffer() == nullptr);
    CHECK(pool.blocked_acquisitions() == 7);

    pool.release_all_for_test();
    auto* image = pool.get_back_buffer();
    REQUIRE(image != nullptr);
    CHECK(pool.allocation_count() == 3);
    CHECK(pool.blocked_acquisitions() == 7);

    // The reused frame becomes the drawing target; the previously attached
    // one stays presented and the third is now a reclaimable spare.
    pool.release_spare_buffers();
    CHECK(pool.live_frames() == 2);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();
    pool.release_spare_buffers();
    CHECK(pool.live_frames() == 1);
}

TEST_CASE("ShmBufferPool invalidates geometry/format and reclaims spares") {
    ShmBufferPool pool;
    pool.resize(64, 48);
    auto* a = pool.get_back_buffer();
    REQUIRE(a != nullptr);
    CHECK_FALSE(pool.opaque());

    pool.set_opaque(true);
    CHECK(pool.opaque());
    CHECK(pool.valid());
    auto* b = pool.get_back_buffer();
    REQUIRE(b != nullptr);
    CHECK(pool.allocation_count() == 2);
    CHECK(pixman_image_get_format(pool.image().get()) == PIXMAN_a8r8g8b8);
    CHECK(pool.live_frames() == 1);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();

    pool.resize(80, 48);
    CHECK(pool.valid());
    auto* c = pool.get_back_buffer();
    REQUIRE(c != nullptr);
    CHECK(c != b);
    CHECK(pool.live_frames() == 2);
    pool.prepare_present();
    pool.did_present();
    pool.release_all_for_test();
    // Superseding the old-geometry frame makes it reclaimable immediately.
    CHECK(pool.live_frames() == 1);
    pool.release_spare_buffers();
    CHECK(pool.live_frames() == 1);

    pool.resize(0, 0);
    CHECK_FALSE(pool.valid());
    CHECK(pool.get_back_buffer() == nullptr);
    pool.resize(-1, 8);
    CHECK(pool.get_back_buffer() == nullptr);
    pool.resize(std::numeric_limits<int>::max(), 64);
    CHECK(pool.get_back_buffer() == nullptr);
    CHECK(pool.allocation_count() == 3);
}

TEST_CASE("ShmBufferPool pixels stay alive through the last raw Pixman reference") {
    gritty::util::PixmanImage retained;
    {
        ShmBufferPool pool;
        pool.resize(16, 16);
        auto* image = pool.get_back_buffer();
        REQUIRE(image != nullptr);
        pixman_image_get_data(image)[0] = 0xFF123456;
        retained.reset(pixman_image_ref(image));
        pool.resize(32, 16);
        CHECK(retained.data()[0] == 0xFF123456);
    }
    CHECK(retained.data()[0] == 0xFF123456);
    retained.reset();
}
