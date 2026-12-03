#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "platform/pal_interfaces.hpp"

namespace gritty::platform::wayland {

class EpollRunLoop;
class WaylandDisplay;
struct WaylandClipboardState;

// Asynchronous pipe helpers used by clipboard transfers. Both take ownership
// of fd and close it exactly once. The callbacks run on the event-loop thread.
void async_write_pipe(
    EpollRunLoop& loop,
    int fd,
    std::shared_ptr<const std::string> payload,
    std::function<void()> on_done = {});

void async_read_pipe(
    EpollRunLoop& loop,
    int fd,
    size_t max_bytes,
    int timeout_ms,
    std::function<void(std::string)> on_done);

// wl_data_device clipboard + primary selection. All Wayland transfers are
// non-blocking; only IClipboard::paste_text() (OSC 52 read) performs the
// bounded synchronous poll required by the terminal protocol.
class WaylandClipboard final {
public:
    using PasteCallback = std::function<void(std::string_view)>;

    explicit WaylandClipboard(WaylandDisplay& display);
    ~WaylandClipboard();

    WaylandClipboard(const WaylandClipboard&) = delete;
    WaylandClipboard& operator=(const WaylandClipboard&) = delete;

    void set_clipboard(std::string_view text);
    void request_clipboard_paste(PasteCallback callback);
    void request_primary_paste(PasteCallback callback);
    [[nodiscard]] std::string paste_text();

private:
    std::unique_ptr<WaylandClipboardState> impl_;
};

class WaylandClipboardAdapter final : public IClipboard {
public:
    explicit WaylandClipboardAdapter(WaylandClipboard* clipboard)
        : clipboard_(clipboard) {}

    void copy_text(std::string_view text) override {
        if (clipboard_) clipboard_->set_clipboard(text);
    }

    std::string paste_text() override {
        return clipboard_ ? clipboard_->paste_text() : std::string{};
    }

private:
    WaylandClipboard* clipboard_{nullptr};
};

} // namespace gritty::platform::wayland
