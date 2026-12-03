// Clipboard, primary selection and asynchronous pipe helpers adapted from
// foot: wayland.c / selection.c (MIT). Copyright (c) 2019 Daniel Eklöf.
// MIT license: third-party/foot-LICENSE.txt.
#include "platform/linux/wl_clipboard.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <wayland-client.h>

#include "platform/linux/epoll_loop.hpp"
#include "platform/linux/wayland_display.hpp"
#include "primary-selection-unstable-v1-client-protocol.h"

namespace gritty::platform::wayland {
namespace {

constexpr size_t kMaxPasteBytes = 16 * 1024 * 1024;
constexpr int kAsyncPasteTimeoutMs = 2000;
constexpr int kSyncPasteTimeoutMs = 500;

constexpr std::array<std::string_view, 4> kPreferredMimes = {
    "text/plain;charset=utf-8",
    "UTF8_STRING",
    "text/plain",
    "STRING",
};

constexpr std::array<const char*, 4> kOfferedMimes = {
    "text/plain;charset=utf-8",
    "text/plain",
    "UTF8_STRING",
    "STRING",
};

bool set_nonblock_cloexec(int fd) noexcept {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return false;
    if (::fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return false;
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0) return false;
    return true;
}

bool source_mime_supported(const char* mime) noexcept {
    if (!mime) return false;
    for (const char* supported : kOfferedMimes) {
        if (std::strcmp(mime, supported) == 0) return true;
    }
    return false;
}

std::string preferred_mime(const std::vector<std::string>& mimes) {
    for (const auto wanted : kPreferredMimes) {
        for (const auto& available : mimes) {
            if (available == wanted) return available;
        }
    }
    return {};
}

struct PipeWriterState {
    EpollRunLoop* loop{nullptr};
    int fd{-1};
    std::shared_ptr<const std::string> payload;
    size_t offset{0};
    std::function<void()> done;

    ~PipeWriterState() {
        if (fd >= 0) ::close(fd);
    }

    void finish() {
        if (fd < 0) return;
        const int closing = fd;
        fd = -1;
        loop->remove_fd(closing);
        ::close(closing);
        auto callback = std::move(done);
        done = {};
        if (callback) callback();
    }

    void on_writable() {
        if (fd < 0) return;
        if (!payload) {
            finish();
            return;
        }
        while (offset < payload->size()) {
            const ssize_t written = ::write(
                fd, payload->data() + offset, payload->size() - offset);
            if (written > 0) {
                offset += static_cast<size_t>(written);
                continue;
            }
            if (written < 0 && errno == EINTR) continue;
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            }
            finish();
            return;
        }
        finish();
    }
};

struct PipeReaderState {
    EpollRunLoop* loop{nullptr};
    int fd{-1};
    size_t max_bytes{0};
    std::string data;
    std::function<void(std::string)> done;
    bool finished{false};

    ~PipeReaderState() {
        if (fd >= 0) ::close(fd);
    }

    [[nodiscard]] uintptr_t owner() const noexcept {
        return reinterpret_cast<uintptr_t>(this);
    }

    void finish() {
        if (finished) return;
        finished = true;
        const int closing = fd;
        fd = -1;
        if (closing >= 0) {
            loop->remove_fd(closing);
            ::close(closing);
        }
        loop->cancel_scoped_timer(owner(), IEventLoop::TimerId::Default);
        auto callback = std::move(done);
        done = {};
        if (callback) callback(std::move(data));
    }

    void on_readable(uint32_t events) {
        if (finished) return;
        const bool error = (events & IEventLoop::EventError) != 0;
        while (data.size() < max_bytes) {
            char buffer[64 * 1024];
            const size_t want =
                std::min(sizeof(buffer), max_bytes - data.size());
            const ssize_t n = ::read(fd, buffer, want);
            if (n > 0) {
                data.append(buffer, static_cast<size_t>(n));
                continue;
            }
            if (n == 0) {
                finish();
                return;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // EPOLLHUP/EPOLLERR can accompany readable data. Drain that
                // data first, then finish once the pipe reports EAGAIN.
                if (error) finish();
                return;
            }
            finish();
            return;
        }
        finish();
    }
};

} // namespace

void async_write_pipe(
    EpollRunLoop& loop,
    int fd,
    std::shared_ptr<const std::string> payload,
    std::function<void()> on_done
) {
    if (fd < 0) return;
    if (!set_nonblock_cloexec(fd)) {
        ::close(fd);
        return;
    }

    auto state = std::make_shared<PipeWriterState>();
    state->loop = &loop;
    state->fd = fd;
    state->payload = std::move(payload);
    state->done = std::move(on_done);

    // An empty payload (or an already-broken pipe) completes synchronously.
    state->on_writable();
    if (state->fd < 0) return;

    loop.add_fd(fd, IEventLoop::EventWritable,
        [state](int, uint32_t events) {
            if (events & IEventLoop::EventError) {
                state->finish();
                return;
            }
            state->on_writable();
        });
}

void async_read_pipe(
    EpollRunLoop& loop,
    int fd,
    size_t max_bytes,
    int timeout_ms,
    std::function<void(std::string)> on_done
) {
    if (fd < 0) return;
    if (!set_nonblock_cloexec(fd)) {
        ::close(fd);
        return;
    }

    auto state = std::make_shared<PipeReaderState>();
    state->loop = &loop;
    state->fd = fd;
    state->max_bytes = max_bytes;
    state->done = std::move(on_done);

    // Drain what is already available; only register if the peer is not done.
    state->on_readable(IEventLoop::EventReadable);
    if (state->fd < 0) return;

    loop.add_fd(fd, IEventLoop::EventReadable,
        [state](int, uint32_t events) { state->on_readable(events); });
    loop.set_scoped_timer(
        state->owner(), IEventLoop::TimerId::Default,
        std::max(1, timeout_ms), [state] { state->finish(); });
}

struct ClipboardOffer {
    wl_data_offer* proxy{nullptr};
    std::vector<std::string> mimes;
};

struct PrimaryOffer {
    zwp_primary_selection_offer_v1* proxy{nullptr};
    std::vector<std::string> mimes;
};

struct WaylandClipboardState {
    WaylandDisplay* display{nullptr};
    wl_data_device* data_device{nullptr};
    zwp_primary_selection_device_v1* primary_device{nullptr};

    std::unordered_map<wl_data_offer*, ClipboardOffer> clipboard_offers;
    wl_data_offer* clipboard_offer{nullptr};
    wl_data_offer* dnd_offer{nullptr};
    std::unordered_map<zwp_primary_selection_offer_v1*, PrimaryOffer>
        primary_offers;
    zwp_primary_selection_offer_v1* primary_offer{nullptr};

    wl_data_source* source{nullptr};
    std::string local_text;
    std::shared_ptr<const std::string> local_payload;

    explicit WaylandClipboardState(WaylandDisplay& wayland);
    ~WaylandClipboardState();

    void clear_local_selection();
    void ensure_clipboard_offer(wl_data_offer* offer);
    void set_clipboard_offer(wl_data_offer* offer);
    void ensure_primary_offer(zwp_primary_selection_offer_v1* offer);
    void set_primary_offer(zwp_primary_selection_offer_v1* offer);

    void set_clipboard(std::string_view text);
    void request_paste(bool primary, WaylandClipboard::PasteCallback callback);
    [[nodiscard]] std::string paste_text();
};

namespace {

void data_source_target(void*, wl_data_source*, const char*) {}

void data_source_send(
    void* data,
    wl_data_source*,
    const char* mime,
    int32_t fd
) {
    auto* state = static_cast<WaylandClipboardState*>(data);
    if (fd < 0) return;
    if (!state->local_payload || !source_mime_supported(mime)) {
        ::close(fd);
        return;
    }
    if (!set_nonblock_cloexec(fd)) {
        ::close(fd);
        return;
    }
    auto* loop = state->display ? state->display->loop() : nullptr;
    if (!loop) {
        ::close(fd);
        return;
    }
    async_write_pipe(*loop, fd, state->local_payload, {});
}

void data_source_cancelled(void* data, wl_data_source* source) {
    auto* state = static_cast<WaylandClipboardState*>(data);
    if (state->source == source) {
        state->clear_local_selection();
    } else {
        wl_data_source_destroy(source);
    }
}

void data_source_dnd_drop_performed(void*, wl_data_source*) {}
void data_source_dnd_finished(void*, wl_data_source*) {}
void data_source_action(void*, wl_data_source*, uint32_t) {}

const wl_data_source_listener kDataSourceListener = {
    .target = data_source_target,
    .send = data_source_send,
    .cancelled = data_source_cancelled,
    .dnd_drop_performed = data_source_dnd_drop_performed,
    .dnd_finished = data_source_dnd_finished,
    .action = data_source_action,
};

void data_offer_offer(void* data, wl_data_offer* offer, const char* mime) {
    if (!mime) return;
    auto* state = static_cast<WaylandClipboardState*>(data);
    const auto it = state->clipboard_offers.find(offer);
    if (it == state->clipboard_offers.end()) return;
    it->second.mimes.emplace_back(mime);
}

void data_offer_source_actions(void*, wl_data_offer*, uint32_t) {}
void data_offer_action(void*, wl_data_offer*, uint32_t) {}

const wl_data_offer_listener kDataOfferListener = {
    .offer = data_offer_offer,
    .source_actions = data_offer_source_actions,
    .action = data_offer_action,
};

void data_device_data_offer(
    void* data,
    wl_data_device*,
    wl_data_offer* offer
) {
    if (!offer) return;
    auto& state = *static_cast<WaylandClipboardState*>(data);
    if (offer == state.dnd_offer) return;
    state.ensure_clipboard_offer(offer);
}

void destroy_dnd_offer(WaylandClipboardState& state) {
    if (!state.dnd_offer) return;
    if (state.clipboard_offer == state.dnd_offer) state.clipboard_offer = nullptr;
    const auto it = state.clipboard_offers.find(state.dnd_offer);
    if (it != state.clipboard_offers.end()) state.clipboard_offers.erase(it);
    wl_data_offer_destroy(state.dnd_offer);
    state.dnd_offer = nullptr;
}

void data_device_enter(
    void* data,
    wl_data_device*,
    uint32_t serial,
    wl_surface*,
    wl_fixed_t,
    wl_fixed_t,
    wl_data_offer* offer
) {
    auto& state = *static_cast<WaylandClipboardState*>(data);
    if (!offer) return;
    if (state.dnd_offer == offer) {
        wl_data_offer_accept(offer, serial, nullptr);
        return;
    }
    destroy_dnd_offer(state);
    // A DnD offer is also announced through data_offer; it must not remain in
    // the clipboard offer map. Explicitly reject the drag.
    if (state.clipboard_offer == offer) state.clipboard_offer = nullptr;
    const auto it = state.clipboard_offers.find(offer);
    if (it != state.clipboard_offers.end()) state.clipboard_offers.erase(it);
    state.dnd_offer = offer;
    wl_data_offer_accept(offer, serial, nullptr);
}

void data_device_leave(void* data, wl_data_device*) {
    destroy_dnd_offer(*static_cast<WaylandClipboardState*>(data));
}

void data_device_motion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}

void data_device_drop(void* data, wl_data_device*) {
    destroy_dnd_offer(*static_cast<WaylandClipboardState*>(data));
}

void data_device_selection(
    void* data,
    wl_data_device*,
    wl_data_offer* offer
) {
    static_cast<WaylandClipboardState*>(data)->set_clipboard_offer(offer);
}

const wl_data_device_listener kDataDeviceListener = {
    .data_offer = data_device_data_offer,
    .enter = data_device_enter,
    .leave = data_device_leave,
    .motion = data_device_motion,
    .drop = data_device_drop,
    .selection = data_device_selection,
};

void primary_offer_offer(
    void* data,
    zwp_primary_selection_offer_v1* offer,
    const char* mime
) {
    if (!mime) return;
    auto* state = static_cast<WaylandClipboardState*>(data);
    const auto it = state->primary_offers.find(offer);
    if (it == state->primary_offers.end()) return;
    it->second.mimes.emplace_back(mime);
}

const zwp_primary_selection_offer_v1_listener kPrimaryOfferListener = {
    .offer = primary_offer_offer,
};

void primary_device_data_offer(
    void* data,
    zwp_primary_selection_device_v1*,
    zwp_primary_selection_offer_v1* offer
) {
    if (!offer) return;
    static_cast<WaylandClipboardState*>(data)->ensure_primary_offer(offer);
}

void primary_device_selection(
    void* data,
    zwp_primary_selection_device_v1*,
    zwp_primary_selection_offer_v1* offer
) {
    static_cast<WaylandClipboardState*>(data)->set_primary_offer(offer);
}

const zwp_primary_selection_device_v1_listener kPrimaryDeviceListener = {
    .data_offer = primary_device_data_offer,
    .selection = primary_device_selection,
};

} // namespace

WaylandClipboardState::WaylandClipboardState(WaylandDisplay& wayland)
    : display(&wayland) {
    if (auto* manager = display->data_device_manager();
        manager && display->seat()) {
        data_device = wl_data_device_manager_get_data_device(
            manager, display->seat());
        if (data_device) {
            wl_data_device_add_listener(
                data_device, &kDataDeviceListener, this);
        }
    }
    if (auto* manager = display->primary_selection_manager();
        manager && display->seat()) {
        primary_device = zwp_primary_selection_device_manager_v1_get_device(
            manager, display->seat());
        if (primary_device) {
            zwp_primary_selection_device_v1_add_listener(
                primary_device, &kPrimaryDeviceListener, this);
        }
    }
}

WaylandClipboardState::~WaylandClipboardState() {
    if (source) {
        wl_data_source_destroy(source);
        source = nullptr;
    }
    if (dnd_offer) {
        if (clipboard_offer == dnd_offer) clipboard_offer = nullptr;
        const auto it = clipboard_offers.find(dnd_offer);
        if (it != clipboard_offers.end()) clipboard_offers.erase(it);
        wl_data_offer_destroy(dnd_offer);
        dnd_offer = nullptr;
    }
    for (auto& [proxy, offer] : clipboard_offers) {
        (void)offer;
        if (proxy) wl_data_offer_destroy(proxy);
    }
    clipboard_offers.clear();
    for (auto& [proxy, offer] : primary_offers) {
        (void)offer;
        if (proxy) zwp_primary_selection_offer_v1_destroy(proxy);
    }
    primary_offers.clear();
    if (data_device) {
        wl_data_device_destroy(data_device);
        data_device = nullptr;
    }
    if (primary_device) {
        zwp_primary_selection_device_v1_destroy(primary_device);
        primary_device = nullptr;
    }
}

void WaylandClipboardState::clear_local_selection() {
    if (source) {
        wl_data_source_destroy(source);
        source = nullptr;
    }
    local_payload.reset();
    local_text.clear();
}

void WaylandClipboardState::ensure_clipboard_offer(wl_data_offer* offer) {
    if (!offer) return;
    auto [it, inserted] = clipboard_offers.try_emplace(offer);
    if (inserted) {
        it->second.proxy = offer;
        wl_data_offer_add_listener(offer, &kDataOfferListener, this);
    }
}

void WaylandClipboardState::set_clipboard_offer(wl_data_offer* offer) {
    if (offer && offer == dnd_offer) return;
    if (offer) ensure_clipboard_offer(offer);

    std::vector<wl_data_offer*> stale;
    for (const auto& [proxy, entry] : clipboard_offers) {
        (void)entry;
        if (proxy != offer && proxy != dnd_offer) stale.push_back(proxy);
    }
    for (auto* proxy : stale) {
        clipboard_offers.erase(proxy);
        wl_data_offer_destroy(proxy);
    }
    clipboard_offer = offer;
}

void WaylandClipboardState::ensure_primary_offer(
    zwp_primary_selection_offer_v1* offer
) {
    if (!offer) return;
    auto [it, inserted] = primary_offers.try_emplace(offer);
    if (inserted) {
        it->second.proxy = offer;
        zwp_primary_selection_offer_v1_add_listener(
            offer, &kPrimaryOfferListener, this);
    }
}

void WaylandClipboardState::set_primary_offer(
    zwp_primary_selection_offer_v1* offer
) {
    if (offer) ensure_primary_offer(offer);

    std::vector<zwp_primary_selection_offer_v1*> stale;
    for (const auto& [proxy, entry] : primary_offers) {
        (void)entry;
        if (proxy != offer) stale.push_back(proxy);
    }
    for (auto* proxy : stale) {
        primary_offers.erase(proxy);
        zwp_primary_selection_offer_v1_destroy(proxy);
    }
    primary_offer = offer;
}

void WaylandClipboardState::set_clipboard(std::string_view text) {
    local_text.assign(text);
    local_payload = std::make_shared<const std::string>(local_text);

    auto* manager = display ? display->data_device_manager() : nullptr;
    if (!manager || !data_device) {
        if (source) {
            wl_data_source_destroy(source);
            source = nullptr;
        }
        return;
    }

    wl_data_source* new_source =
        wl_data_device_manager_create_data_source(manager);
    if (!new_source) {
        if (source) {
            wl_data_source_destroy(source);
            source = nullptr;
        }
        return;
    }

    wl_data_source_add_listener(new_source, &kDataSourceListener, this);
    for (const char* mime : kOfferedMimes) {
        wl_data_source_offer(new_source, mime);
    }
    wl_data_device_set_selection(
        data_device, new_source, display->last_serial());

    if (source) wl_data_source_destroy(source);
    source = new_source;
    display->flush();
}

void WaylandClipboardState::request_paste(
    bool primary,
    WaylandClipboard::PasteCallback callback
) {
    if (!callback) return;

    if (!primary && local_payload) {
        callback(local_text);
        return;
    }

    std::string mime;
    int read_fd = -1;
    int write_fd = -1;
    wl_data_offer* data_offer = nullptr;
    zwp_primary_selection_offer_v1* primary_offer_proxy = nullptr;

    if (primary) {
        if (!primary_offer) return;
        const auto it = primary_offers.find(primary_offer);
        if (it == primary_offers.end()) return;
        mime = preferred_mime(it->second.mimes);
        primary_offer_proxy = primary_offer;
    } else {
        if (!clipboard_offer) return;
        const auto it = clipboard_offers.find(clipboard_offer);
        if (it == clipboard_offers.end()) return;
        mime = preferred_mime(it->second.mimes);
        data_offer = clipboard_offer;
    }
    if (mime.empty()) return;

    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return;
    read_fd = fds[0];
    write_fd = fds[1];

    if (primary) {
        zwp_primary_selection_offer_v1_receive(
            primary_offer_proxy, mime.c_str(), write_fd);
    } else {
        wl_data_offer_receive(data_offer, mime.c_str(), write_fd);
    }
    ::close(write_fd);
    if (display) display->flush();

    auto* loop = display ? display->loop() : nullptr;
    if (!loop) {
        ::close(read_fd);
        return;
    }
    async_read_pipe(
        *loop, read_fd, kMaxPasteBytes, kAsyncPasteTimeoutMs,
        [callback = std::move(callback)](std::string data) {
            callback(std::string_view(data));
        });
}

std::string WaylandClipboardState::paste_text() {
    if (local_payload) return local_text;

    std::string mime;
    wl_data_offer* data_offer = nullptr;
    if (clipboard_offer) {
        const auto it = clipboard_offers.find(clipboard_offer);
        if (it != clipboard_offers.end()) {
            mime = preferred_mime(it->second.mimes);
            data_offer = clipboard_offer;
        }
    }
    // OSC 52 reads only use the regular clipboard, never primary selection.
    if (!data_offer || mime.empty()) return {};

    int fds[2] = {-1, -1};
    if (::pipe2(fds, O_NONBLOCK | O_CLOEXEC) != 0) return {};
    const int read_fd = fds[0];
    const int write_fd = fds[1];

    wl_data_offer_receive(data_offer, mime.c_str(), write_fd);
    ::close(write_fd);
    if (display) display->flush();

    std::string result;
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(kSyncPasteTimeoutMs);
    while (result.size() < kMaxPasteBytes) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - now).count();
        struct pollfd poll_fd = {.fd = read_fd, .events = POLLIN, .revents = 0};
        const int ready = ::poll(
            &poll_fd, 1, static_cast<int>(std::min<int64_t>(remaining, 1000)));
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) break;

        char buffer[64 * 1024];
        const size_t want =
            std::min(sizeof(buffer), kMaxPasteBytes - result.size());
        const ssize_t n = ::read(read_fd, buffer, want);
        if (n > 0) {
            result.append(buffer, static_cast<size_t>(n));
            continue;
        }
        if (n == 0) break;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
        break;
    }
    ::close(read_fd);
    return result;
}

WaylandClipboard::WaylandClipboard(WaylandDisplay& display)
    : impl_(std::make_unique<WaylandClipboardState>(display)) {}

WaylandClipboard::~WaylandClipboard() = default;

void WaylandClipboard::set_clipboard(std::string_view text) {
    impl_->set_clipboard(text);
}

void WaylandClipboard::request_clipboard_paste(PasteCallback callback) {
    impl_->request_paste(false, std::move(callback));
}

void WaylandClipboard::request_primary_paste(PasteCallback callback) {
    impl_->request_paste(true, std::move(callback));
}

std::string WaylandClipboard::paste_text() {
    return impl_->paste_text();
}

} // namespace gritty::platform::wayland
