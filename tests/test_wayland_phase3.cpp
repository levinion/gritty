#include <doctest/doctest.h>

#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

#include "platform/linux/epoll_loop.hpp"
#include "platform/linux/wayland_ime.hpp"
#include "platform/linux/wayland_surface.hpp"
#include "platform/linux/wl_clipboard.hpp"

using gritty::platform::wayland::EpollRunLoop;
using gritty::platform::wayland::TextInputReducer;
using gritty::platform::wayland::async_read_pipe;
using gritty::platform::wayland::async_write_pipe;
using gritty::platform::wayland::is_safe_external_url;

namespace {

bool make_pipe(int fds[2]) {
    return ::pipe2(fds, O_NONBLOCK | O_CLOEXEC) == 0;
}

template <typename Predicate>
void pump_until(EpollRunLoop& loop, Predicate done, int timeout_ms = 3000) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done() && std::chrono::steady_clock::now() < deadline) {
        loop.poll_once(5);
    }
}

bool fd_closed(int fd) {
    return ::fcntl(fd, F_GETFD) < 0;
}

} // namespace

TEST_CASE("Async pipe transfer handles EAGAIN and multiple chunks") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds));

    std::string expected;
    expected.reserve(400 * 1024);
    for (size_t i = 0; i < 400 * 1024; ++i) {
        expected.push_back(static_cast<char>((i * 131u) & 0xffu));
    }
    auto payload = std::make_shared<const std::string>(expected);

    bool writer_done = false;
    bool reader_done = false;
    std::string received;

    async_write_pipe(loop, fds[1], payload, [&] { writer_done = true; });
    async_read_pipe(loop, fds[0], 1024 * 1024, 2000,
        [&](std::string data) {
            received = std::move(data);
            reader_done = true;
        });

    pump_until(loop, [&] { return writer_done && reader_done; });
    CHECK(writer_done);
    CHECK(reader_done);
    CHECK(received == expected);
    CHECK(fd_closed(fds[0]));
    CHECK(fd_closed(fds[1]));
}

TEST_CASE("Async pipe writer handles EPIPE without crashing") {
    std::signal(SIGPIPE, SIG_IGN);
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds));
    ::close(fds[0]);

    bool done = false;
    auto payload = std::make_shared<const std::string>(300 * 1024, 'x');
    async_write_pipe(loop, fds[1], payload, [&] { done = true; });
    pump_until(loop, [&] { return done; }, 1000);
    CHECK(done);
    CHECK(fd_closed(fds[1]));
}

TEST_CASE("Async pipe reader enforces its byte cap") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds));
    const std::string payload(4096, 'a');
    REQUIRE(::write(fds[1], payload.data(), payload.size()) ==
            static_cast<ssize_t>(payload.size()));
    ::close(fds[1]);

    bool done = false;
    std::string received;
    async_read_pipe(loop, fds[0], 1024, 1000,
        [&](std::string data) {
            received = std::move(data);
            done = true;
        });
    pump_until(loop, [&] { return done; });
    CHECK(done);
    CHECK(received.size() == 1024);
    CHECK(fd_closed(fds[0]));
}

TEST_CASE("Async pipe reader times out and closes its fd") {
    EpollRunLoop loop;
    int fds[2] = {-1, -1};
    REQUIRE(make_pipe(fds));

    bool done = false;
    std::string received = "sentinel";
    async_read_pipe(loop, fds[0], 1024, 20,
        [&](std::string data) {
            received = std::move(data);
            done = true;
        });
    pump_until(loop, [&] { return done; }, 1000);
    CHECK(done);
    CHECK(received.empty());
    CHECK(fd_closed(fds[0]));
    ::close(fds[1]);
}

TEST_CASE("TextInputReducer stages preedit until done") {
    TextInputReducer reducer;
    reducer.on_preedit("abc", 1, 2);
    CHECK(reducer.has_pending_preedit());
    CHECK_FALSE(reducer.has_active_preedit());

    const auto result = reducer.on_done();
    CHECK(result.preedit_changed);
    CHECK(result.preedit_text == "abc");
    CHECK(result.sel_start == 1);
    CHECK(result.sel_end == 2);
    CHECK_FALSE(reducer.has_pending_preedit());
    CHECK(reducer.has_active_preedit());
}

TEST_CASE("TextInputReducer commits and clears active preedit atomically") {
    TextInputReducer reducer;
    reducer.on_preedit("abc", 0, 3);
    const auto first = reducer.on_done();
    CHECK(first.preedit_changed);
    CHECK(reducer.has_active_preedit());

    reducer.on_commit("x");
    reducer.on_preedit("", 0, 0);
    const auto result = reducer.on_done();
    CHECK(result.commit_text == "x");
    CHECK(result.preedit_changed);
    CHECK(result.preedit_text.empty());
    CHECK(result.sel_start == 0);
    CHECK(result.sel_end == 0);
    CHECK_FALSE(reducer.has_active_preedit());
}

TEST_CASE("TextInputReducer clamps cursor offsets") {
    TextInputReducer reducer;
    reducer.on_preedit("abc", -1, -1);
    auto result = reducer.on_done();
    CHECK(result.sel_start == 0);
    CHECK(result.sel_end == 0);

    reducer.on_preedit("abc", 99, 100);
    result = reducer.on_done();
    CHECK(result.sel_start == 3);
    CHECK(result.sel_end == 3);

    reducer.on_preedit("abc", 2, 1);
    result = reducer.on_done();
    CHECK(result.sel_start == 1);
    CHECK(result.sel_end == 2);
}

TEST_CASE("TextInputReducer clears an active preedit on a later done") {
    TextInputReducer reducer;
    reducer.on_preedit("abc", 0, 3);
    REQUIRE(reducer.on_done().preedit_changed);

    const auto cleared = reducer.on_done();
    CHECK(cleared.preedit_changed);
    CHECK(cleared.preedit_text.empty());
    CHECK_FALSE(reducer.has_active_preedit());

    const auto idle = reducer.on_done();
    CHECK_FALSE(idle.preedit_changed);
    CHECK(idle.preedit_text.empty());
}

TEST_CASE("is_safe_external_url accepts supported schemes only") {
    CHECK(is_safe_external_url("https://example.com"));
    CHECK(is_safe_external_url("HTTP://example.com"));
    CHECK(is_safe_external_url("mailto:foo@example.com"));
    CHECK(is_safe_external_url("file:///tmp/example"));

    CHECK_FALSE(is_safe_external_url(""));
    CHECK_FALSE(is_safe_external_url("-flag"));
    CHECK_FALSE(is_safe_external_url("javascript:alert(1)"));
    CHECK_FALSE(is_safe_external_url("ftp://example.com"));
    CHECK_FALSE(is_safe_external_url("https://exa\nmple.com"));
    CHECK_FALSE(is_safe_external_url(" https://example.com"));
    CHECK_FALSE(is_safe_external_url("https://example.com\x7f"));

    const char embedded_nul[] = "https://x\0y";
    CHECK_FALSE(is_safe_external_url(
        std::string_view(embedded_nul, sizeof(embedded_nul) - 1)));
}
