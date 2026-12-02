#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <vector>

#include "platform/pal_interfaces.hpp"
#include "util/raii.hpp"

namespace gritty::platform::wayland {

// Linux epoll/eventfd/timerfd counterpart to KqueueRunLoop. Fd watches use
// level-triggered epoll so a PTY or Wayland socket with unread data is polled
// again immediately. Timers are one-shot and keyed by (owner, TimerId) so the
// sync watchdog, frame coalescing and controller deadlines cannot cancel each
// other.
class EpollRunLoop final : public IEventLoop {
public:
    EpollRunLoop();
    ~EpollRunLoop() override;

    EpollRunLoop(const EpollRunLoop&) = delete;
    EpollRunLoop& operator=(const EpollRunLoop&) = delete;

    void add_fd(int fd, uint32_t events, FdCallback cb) override;
    void remove_fd(int fd) override;
    void set_timer(int delay_ms, std::function<void()> callback) override;
    void set_timer(TimerId id, int delay_ms, std::function<void()> callback) override;
    void set_scoped_timer(
        uintptr_t owner,
        TimerId id,
        int delay_ms,
        std::function<void()> callback
    ) override;
    void post(std::function<void()> callback) override;
    void run() override;
    void stop() override;
    void wake() override;

    // Process pending events once (with optional timeout in ms).
    int poll_once(int timeout_ms = -1);

private:
    struct ScopedTimerKey {
        uintptr_t owner{0};
        uintptr_t id{0};
        bool operator==(const ScopedTimerKey&) const noexcept = default;
    };
    struct ScopedTimerKeyHash {
        size_t operator()(const ScopedTimerKey& k) const noexcept {
            return std::hash<uintptr_t>{}(k.owner) ^
                (std::hash<uintptr_t>{}(k.id) * static_cast<size_t>(0x9e3779b97f4a7c15ULL));
        }
    };
    struct TimerEntry {
        int64_t deadline_ns{0};
        std::function<void()> callback;
    };

    [[nodiscard]] int compute_timeout(int timeout_ms) const noexcept;
    void rearm_timer() noexcept;
    void dispatch_timers();
    void drain_wake() noexcept;
    void drain_posted();

    util::UniqueFd epoll_fd_;
    util::UniqueFd wake_fd_;
    util::UniqueFd timer_fd_;
    std::atomic<bool> running_{false};
    std::unordered_map<int, FdCallback> callbacks_;
    std::unordered_map<ScopedTimerKey, TimerEntry, ScopedTimerKeyHash> timers_;
    std::vector<std::function<void()>> posted_;
};

} // namespace gritty::platform::wayland
