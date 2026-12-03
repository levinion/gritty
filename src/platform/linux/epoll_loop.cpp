#include "platform/linux/epoll_loop.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include <utility>

namespace gritty::platform::wayland {
namespace {

int64_t monotonic_now_ns() noexcept {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + static_cast<int64_t>(ts.tv_nsec);
}

uint32_t map_epoll_events(uint32_t epoll_events) noexcept {
    uint32_t flags = 0;
    if (epoll_events & EPOLLIN) flags |= EpollRunLoop::EventReadable;
    if (epoll_events & EPOLLOUT) flags |= EpollRunLoop::EventWritable;
    if (epoll_events & (EPOLLERR | EPOLLHUP)) flags |= EpollRunLoop::EventError;
    return flags;
}

} // namespace

EpollRunLoop::EpollRunLoop() {
    epoll_fd_.reset(::epoll_create1(EPOLL_CLOEXEC));
    wake_fd_.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));

    if (epoll_fd_.valid() && wake_fd_.valid()) {
        struct epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = wake_fd_.get();
        ::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, wake_fd_.get(), &event);
    }

    // A single timerfd is armed to the earliest pending deadline. The kernel
    // therefore wakes the loop exactly once per timer batch, and cancellation
    // of a sibling timer only requires re-arming this fd.
    timer_fd_.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC));
    if (epoll_fd_.valid() && timer_fd_.valid()) {
        struct epoll_event event{};
        event.events = EPOLLIN;
        event.data.fd = timer_fd_.get();
        ::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, timer_fd_.get(), &event);
    }
}

EpollRunLoop::~EpollRunLoop() = default;

void EpollRunLoop::add_fd(int fd, uint32_t events, FdCallback cb) {
    if (!epoll_fd_.valid() || fd < 0 ||
        fd == wake_fd_.get() || fd == timer_fd_.get()) {
        return;
    }

    uint32_t epoll_events = EPOLLERR | EPOLLHUP;
    if (events & EventReadable) epoll_events |= EPOLLIN;
    if (events & EventWritable) epoll_events |= EPOLLOUT;

    struct epoll_event event{};
    event.events = epoll_events;
    event.data.fd = fd;

    const auto [entry, inserted] =
        callbacks_.insert_or_assign(fd, std::move(cb));
    (void)entry;

    const int op = inserted ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
    if (::epoll_ctl(epoll_fd_.get(), op, fd, &event) == 0) return;

    // EPOLL_CTL_MOD can report ENOENT when a previously closed fd was
    // automatically removed by the kernel; re-add it instead of dropping the
    // watch. The caller only ever observes the last registered callback.
    if (op == EPOLL_CTL_MOD && errno == ENOENT &&
        ::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_ADD, fd, &event) == 0) {
        return;
    }
    callbacks_.erase(fd);
}

void EpollRunLoop::remove_fd(int fd) {
    if (!epoll_fd_.valid() || fd < 0 ||
        fd == wake_fd_.get() || fd == timer_fd_.get()) {
        return;
    }
    callbacks_.erase(fd);
    ::epoll_ctl(epoll_fd_.get(), EPOLL_CTL_DEL, fd, nullptr);
}

void EpollRunLoop::set_timer(int delay_ms, std::function<void()> callback) {
    set_timer(TimerId::Default, delay_ms, std::move(callback));
}

void EpollRunLoop::set_timer(
    TimerId id,
    int delay_ms,
    std::function<void()> callback
) {
    set_scoped_timer(0, id, delay_ms, std::move(callback));
}

void EpollRunLoop::set_scoped_timer(
    uintptr_t owner,
    TimerId id,
    int delay_ms,
    std::function<void()> callback
) {
    const ScopedTimerKey key{owner, static_cast<uintptr_t>(id)};

    if (!callback || delay_ms <= 0) {
        const auto it = timers_.find(key);
        if (it == timers_.end()) return;
        timers_.erase(it);
        rearm_timer();
        return;
    }

    timers_.insert_or_assign(
        key,
        TimerEntry{
            .deadline_ns = monotonic_now_ns() + static_cast<int64_t>(delay_ms) * 1'000'000,
            .callback = std::move(callback),
        });
    rearm_timer();
}

void EpollRunLoop::rearm_timer() noexcept {
    if (!timer_fd_.valid()) return;

    struct itimerspec spec{};
    if (!timers_.empty()) {
        int64_t earliest = std::numeric_limits<int64_t>::max();
        for (const auto& [key, timer] : timers_) {
            (void)key;
            earliest = std::min(earliest, timer.deadline_ns);
        }
        int64_t delta = earliest - monotonic_now_ns();
        if (delta < 0) delta = 0;
        spec.it_value.tv_sec = static_cast<time_t>(delta / 1'000'000'000);
        spec.it_value.tv_nsec = static_cast<long>(delta % 1'000'000'000);
        // A zero it_value disarms the timer, so overdue deadlines need a
        // minimal non-zero value to fire on the next poll.
        if (spec.it_value.tv_sec == 0 && spec.it_value.tv_nsec == 0) {
            spec.it_value.tv_nsec = 1;
        }
    }
    ::timerfd_settime(timer_fd_.get(), 0, &spec, nullptr);
}

void EpollRunLoop::dispatch_timers() {
    const int64_t now = monotonic_now_ns();
    std::vector<ScopedTimerKey> due;
    due.reserve(timers_.size());
    for (const auto& [key, timer] : timers_) {
        if (timer.deadline_ns <= now) due.push_back(key);
    }

    for (const auto& key : due) {
        const auto it = timers_.find(key);
        // A callback may have cancelled this timer, or rescheduled the same
        // key past the current tick. Re-check instead of firing stale work.
        if (it == timers_.end() || it->second.deadline_ns > now) continue;
        auto callback = std::move(it->second.callback);
        timers_.erase(it);
        if (callback) callback();
    }
    rearm_timer();
}

void EpollRunLoop::post(std::function<void()> callback) {
    if (!callback) return;
    posted_.push_back(std::move(callback));
    wake();
}

void EpollRunLoop::drain_posted() {
    while (!posted_.empty()) {
        std::vector<std::function<void()>> batch;
        batch.swap(posted_);
        for (auto& fn : batch) {
            if (fn) fn();
        }
    }
}

void EpollRunLoop::wake() {
    if (!wake_fd_.valid()) return;
    const uint64_t one = 1;
    const ssize_t written = ::write(wake_fd_.get(), &one, sizeof(one));
    (void)written;
}

void EpollRunLoop::drain_wake() noexcept {
    if (!wake_fd_.valid()) return;
    uint64_t value = 0;
    while (::read(wake_fd_.get(), &value, sizeof(value)) == sizeof(value)) {}
}

void EpollRunLoop::stop() {
    running_.store(false, std::memory_order_relaxed);
    wake();
}

void EpollRunLoop::run() {
    if (!epoll_fd_.valid()) return;
    running_.store(true, std::memory_order_relaxed);
    while (running_.load(std::memory_order_relaxed)) {
        if (poll_once(-1) < 0) break;
    }
    running_.store(false, std::memory_order_relaxed);
}

int EpollRunLoop::compute_timeout(int timeout_ms) const noexcept {
    int result = timeout_ms;
    if (timers_.empty()) return result;

    int64_t earliest = std::numeric_limits<int64_t>::max();
    for (const auto& [key, timer] : timers_) {
        (void)key;
        earliest = std::min(earliest, timer.deadline_ns);
    }
    const int64_t now = monotonic_now_ns();
    int64_t wait_ms = 0;
    if (earliest > now) {
        wait_ms = (earliest - now + 999'999) / 1'000'000;
    }
    if (wait_ms > std::numeric_limits<int>::max()) {
        wait_ms = std::numeric_limits<int>::max();
    }
    const int timer_timeout = static_cast<int>(wait_ms);
    if (result < 0 || timer_timeout < result) result = timer_timeout;
    return result;
}

int EpollRunLoop::poll_once(int timeout_ms) {
    if (!epoll_fd_.valid()) return -1;

    struct epoll_event events[64];
    const int n = ::epoll_wait(
        epoll_fd_.get(), events, 64, compute_timeout(timeout_ms));
    if (n < 0) {
        if (errno == EINTR) {
            drain_posted();
            return 0;
        }
        drain_posted();
        return -1;
    }

    bool timer_expired = false;
    for (int i = 0; i < n; ++i) {
        const int fd = events[i].data.fd;
        if (fd == wake_fd_.get()) {
            drain_wake();
            continue;
        }
        if (fd == timer_fd_.get()) {
            uint64_t expirations = 0;
            while (::read(timer_fd_.get(), &expirations, sizeof(expirations)) ==
                   sizeof(expirations)) {}
            timer_expired = true;
            continue;
        }

        const auto it = callbacks_.find(fd);
        if (it == callbacks_.end()) continue;
        // Copy the callback: it may remove or replace its own watch while
        // running, invalidating the map iterator.
        FdCallback callback = it->second;
        if (!callback) continue;
        callback(fd, map_epoll_events(events[i].events));
    }

    if (timer_expired) dispatch_timers();
    drain_posted();
    return n;
}

} // namespace gritty::platform::wayland
