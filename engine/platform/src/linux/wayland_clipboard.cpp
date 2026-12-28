// SPDX-License-Identifier: Apache-2.0
// The clipboard and dropped files over wl_data_device. The data moves through pipes between the
// clients: a poll of zero timeout before each read and write keeps the frame loop from waiting for
// the other one.

#include "linux/wayland_helpers.hpp"

#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>

#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <charconv>
#include <climits>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace kagami::platform::detail {
namespace {

/// Best first. The last ones are the names of X11, which Xwayland passes on.
constexpr std::array<const char*, 5> kTextTypes{"text/plain;charset=utf-8", "UTF8_STRING",
                                                "text/plain", "STRING", "TEXT"};
constexpr const char* kFileType = "text/uri-list";
constexpr std::uint64_t kStallNs = 2'000'000'000; ///< Without one byte.
constexpr std::size_t kPasteLimit = std::size_t{16} << 20U;

/// Whether `events` hold for the pipe now. True on its end as well: read() and write() report it.
bool ready(int fd, short events) {
    pollfd descriptor{.fd = fd, .events = events, .revents = 0};
    return poll(&descriptor, 1, 0) > 0;
}

/// write() that returns EPIPE if the reader is gone, without the signal that ends the process.
ssize_t writePipe(int fd, std::string_view bytes) {
    sigset_t pipeSignal{};
    sigset_t previous{};
    sigemptyset(&pipeSignal);
    sigaddset(&pipeSignal, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipeSignal, &previous);
    const ssize_t written = write(fd, bytes.data(), bytes.size());
    const int error = errno;
    if (written < 0 && error == EPIPE) {
        constexpr timespec kNow{};
        sigtimedwait(&pipeSignal, nullptr, &kNow);
    }
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
    errno = error;
    return written;
}

/// Rejects overlong forms, surrogates and values above U+10FFFF.
bool validUtf8(std::string_view text) {
    for (std::size_t at = 0; at < text.size();) {
        const auto lead = static_cast<unsigned char>(text[at++]);
        if (lead < 0x80) {
            continue;
        }
        if (lead < 0xC2 || lead > 0xF4) {
            return false;
        }
        const auto trail = static_cast<std::size_t>(std::countl_one(lead)) - 1;
        if (text.size() - at < trail) {
            return false;
        }
        std::uint32_t value = lead & (0x3FU >> trail);
        for (std::size_t n = 0; n < trail; ++n) {
            const auto byte = static_cast<unsigned char>(text[at++]);
            if ((byte & 0xC0U) != 0x80U) {
                return false;
            }
            value = (value << 6U) | (byte & 0x3FU);
        }
        if ((trail == 2 && value < 0x800) || (trail == 3 && value < 0x10000) || value > 0x10FFFF ||
            (value >= 0xD800 && value < 0xE000)) {
            return false;
        }
    }
    return true;
}

/// The text once all of it has come. Gives up one that is too long or that stalls.
std::optional<std::string> readAll(std::optional<ClipboardPaste>& from, std::uint64_t now) {
    std::array<char, 65536> buffer{};
    while (from && ready(from->fd, POLLIN)) {
        const ssize_t bytes = read(from->fd, buffer.data(), buffer.size());
        if (bytes > 0 && from->text.size() < kPasteLimit) {
            from->text.append(buffer.data(), static_cast<std::size_t>(bytes));
            from->deadlineNs = now + kStallNs;
            continue;
        }
        close(from->fd);
        std::string text = std::move(from->text);
        from.reset();
        if (bytes == 0) {
            return text;
        }
        logWarn("cannot paste or drop: the data is broken or too long");
    }
    if (from && now > from->deadlineNs) {
        logWarn("cannot paste or drop: the owner of the data does not answer");
        close(from->fd);
        from.reset();
    }
    return std::nullopt;
}

/// The path of a file URI on this machine; other URIs have none.
std::optional<std::filesystem::path> pathOf(std::string_view uri) {
    constexpr std::string_view kScheme = "file://";
    if (!uri.starts_with(kScheme)) {
        return std::nullopt;
    }
    uri.remove_prefix(kScheme.size());
    const std::size_t root = uri.find('/');
    if (root == std::string_view::npos) {
        return std::nullopt;
    }
    if (const std::string_view host = uri.substr(0, root); !host.empty() && host != "localhost") {
        std::array<char, HOST_NAME_MAX + 1> own{};
        if (gethostname(own.data(), own.size() - 1) != 0 || host != own.data()) {
            return std::nullopt;
        }
    }
    uri.remove_prefix(root);
    std::string path;
    for (std::size_t at = 0; at < uri.size(); ++at) {
        if (uri[at] != '%') {
            path += uri[at];
            continue;
        }
        const std::string_view digits = uri.substr(at + 1, 2);
        unsigned byte = 0;
        const char* end = std::to_address(digits.end());
        const auto parsed = std::from_chars(std::to_address(digits.begin()), end, byte, 16);
        if (digits.size() != 2 || parsed.ec != std::errc{} || parsed.ptr != end || byte == 0) {
            return std::nullopt;
        }
        path += static_cast<char>(byte);
        at += 2;
    }
    return path;
}

} // namespace

void WaylandWindow::createDataDevice() {
    if (seat_ == nullptr || dataDeviceManager_ == nullptr || dataDevice_ != nullptr) {
        return;
    }
    static constexpr wl_data_device_listener kListener{
        .data_offer = [](void* data, wl_data_device*,
                         wl_data_offer* offer) { self(data)->onDataOffer(offer); },
        .enter =
            [](void* data, wl_data_device*, std::uint32_t serial, wl_surface*, wl_fixed_t x,
               wl_fixed_t y, wl_data_offer* offer) {
                self(data)->dragX_ = wl_fixed_to_double(x);
                self(data)->dragY_ = wl_fixed_to_double(y);
                self(data)->onDragEnter(serial, offer);
            },
        .leave =
            [](void* data, wl_data_device*) {
                self(data)->forgetOffer(std::exchange(self(data)->dragged_, nullptr));
            },
        .motion =
            [](void* data, wl_data_device*, std::uint32_t, wl_fixed_t x, wl_fixed_t y) {
                self(data)->dragX_ = wl_fixed_to_double(x);
                self(data)->dragY_ = wl_fixed_to_double(y);
            },
        .drop = [](void* data, wl_data_device*) { self(data)->onDrop(); },
        .selection = [](void* data, wl_data_device*,
                        wl_data_offer* offer) { self(data)->onSelection(offer); },
    };
    dataDevice_ = wl_data_device_manager_get_data_device(dataDeviceManager_, seat_);
    wl_data_device_add_listener(dataDevice_, &kListener, this);
}

void WaylandWindow::onDataOffer(wl_data_offer* offer) {
    static constexpr wl_data_offer_listener kListener{
        .offer =
            [](void* data, wl_data_offer* offered, const char* type) {
                auto& offers = self(data)->dataOffers_;
                const auto entry = std::ranges::find(offers, offered, &DataOffer::offer);
                if (entry == offers.end()) {
                    return;
                }
                entry->files = entry->files || std::string_view(type) == kFileType;
                const auto* const known = std::ranges::find(kTextTypes, std::string_view(type));
                if (known != kTextTypes.end()) {
                    entry->type =
                        std::min(entry->type, static_cast<std::size_t>(known - kTextTypes.begin()));
                }
            },
        .source_actions = [](void*, wl_data_offer*, std::uint32_t) {},
        .action = [](void*, wl_data_offer*, std::uint32_t) {},
    };
    dataOffers_.push_back({.offer = offer});
    wl_data_offer_add_listener(offer, &kListener, this);
}

void WaylandWindow::onSelection(wl_data_offer* offer) {
    forgetOffer(std::exchange(selection_, offer));
}

void WaylandWindow::forgetOffer(wl_data_offer* offer) noexcept {
    if (offer != nullptr) {
        std::erase_if(dataOffers_, [&](const DataOffer& entry) { return entry.offer == offer; });
        wl_data_offer_destroy(offer);
    }
}

void WaylandWindow::onDragEnter(std::uint32_t serial, wl_data_offer* offer) {
    forgetOffer(std::exchange(dragged_, offer));
    const auto entry = std::ranges::find(dataOffers_, offer, &DataOffer::offer);
    if (entry == dataOffers_.end()) {
        return; // The window itself drags something.
    }
    wl_data_offer_accept(offer, serial, entry->files ? kFileType : nullptr);
    if (wl_data_offer_get_version(offer) >= WL_DATA_OFFER_SET_ACTIONS_SINCE_VERSION) {
        const std::uint32_t action = entry->files ? WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY
                                                  : WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
        wl_data_offer_set_actions(offer, action, action);
    }
}

void WaylandWindow::onDrop() {
    wl_data_offer* offer = std::exchange(dragged_, nullptr);
    const auto entry = std::ranges::find(dataOffers_, offer, &DataOffer::offer);
    if (entry == dataOffers_.end() || !entry->files) {
        forgetOffer(offer);
        return;
    }
    if (drop_) { // The last one has not come yet.
        close(drop_->fd);
    }
    forgetOffer(std::exchange(dropped_, offer));
    drop_ = receive(offer, kFileType);
}

std::optional<ClipboardPaste> WaylandWindow::receive(wl_data_offer* offer, const char* type) {
    std::array<int, 2> ends{};
    if (pipe2(ends.data(), O_CLOEXEC) != 0) {
        logWarn("cannot paste or drop: no pipe");
        return std::nullopt;
    }
    wl_data_offer_receive(offer, type, ends[1]);
    close(ends[1]); // The request holds its own copy.
    wl_display_flush(display_);
    ClipboardPaste transfer;
    transfer.fd = ends[0];
    transfer.deadlineNs = monotonicNanoseconds() + kStallNs;
    return transfer;
}

void WaylandWindow::takeFiles(std::string_view uris) {
    FileDropEvent event{.paths = {}, .x = dragX_ * scale_, .y = dragY_ * scale_};
    for (const auto line : std::views::split(uris, '\n')) { // RFC 2483: CRLF, # for comments.
        std::string_view uri(line.begin(), line.end());
        uri = uri.substr(0, uri.find('\r'));
        if (auto path = pathOf(uri)) {
            event.paths.push_back(std::move(*path));
        }
    }
    if (!event.paths.empty()) {
        push(std::move(event));
    }
}

void WaylandWindow::setClipboard(std::string text) {
    copied_ = std::make_shared<const std::string>(std::move(text));
    if (dataDevice_ == nullptr) {
        return; // Copy and paste still work inside the window.
    }
    static constexpr wl_data_source_listener kListener{
        .target = [](void*, wl_data_source*, const char*) {},
        .send =
            [](void* data, wl_data_source*, const char*, std::int32_t fd) {
                WaylandWindow* window = self(data);
                ClipboardCopy copy;
                copy.fd = fd;
                copy.deadlineNs = monotonicNanoseconds() + kStallNs;
                copy.text = window->copied_;
                window->copies_.push_back(std::move(copy));
            },
        .cancelled =
            [](void* data, wl_data_source*) {
                // Another client has copied something.
                self(data)->copied_.reset();
                destroyIf(self(data)->dataSource_, wl_data_source_destroy);
            },
        .dnd_drop_performed = [](void*, wl_data_source*) {},
        .dnd_finished = [](void*, wl_data_source*) {},
        .action = [](void*, wl_data_source*, std::uint32_t) {},
    };
    wl_data_source* source = wl_data_device_manager_create_data_source(dataDeviceManager_);
    wl_data_source_add_listener(source, &kListener, this);
    for (const char* type : kTextTypes) {
        wl_data_source_offer(source, type);
    }
    wl_data_device_set_selection(dataDevice_, source, inputSerial_);
    destroyIf(dataSource_, wl_data_source_destroy);
    dataSource_ = source;
    wl_display_flush(display_);
}

void WaylandWindow::requestPaste() {
    if (copied_ != nullptr) {
        push(PasteEvent{*copied_});
        return;
    }
    const auto entry = std::ranges::find(dataOffers_, selection_, &DataOffer::offer);
    if (entry == dataOffers_.end() || entry->type >= kTextTypes.size()) {
        return;
    }
    if (paste_) {
        close(paste_->fd);
    }
    paste_ = receive(selection_, kTextTypes.at(entry->type));
}

void WaylandWindow::pumpClipboard() {
    const std::uint64_t now = monotonicNanoseconds();
    std::erase_if(copies_, [&](ClipboardCopy& copy) {
        while (copy.sent < copy.text->size() && ready(copy.fd, POLLOUT)) {
            // A pipe that is ready takes this many bytes at once.
            const ssize_t bytes =
                writePipe(copy.fd, std::string_view(*copy.text).substr(copy.sent, PIPE_BUF));
            if (bytes <= 0) {
                close(copy.fd);
                return true;
            }
            copy.sent += static_cast<std::size_t>(bytes);
            copy.deadlineNs = now + kStallNs;
        }
        if (copy.sent == copy.text->size() || now > copy.deadlineNs) {
            close(copy.fd);
            return true;
        }
        return false;
    });

    if (std::optional<std::string> text = readAll(paste_, now)) {
        if (validUtf8(*text)) {
            std::size_t kept = 0;
            for (std::size_t at = 0; at < text->size(); ++at) {
                if (!std::string_view(*text).substr(at).starts_with("\r\n")) {
                    (*text)[kept++] = (*text)[at];
                }
            }
            text->resize(kept);
            push(PasteEvent{std::move(*text)});
        } else {
            logWarn("cannot paste: the clipboard is not UTF-8");
        }
    }
    pumpDrop(now);
}

void WaylandWindow::pumpDrop(std::uint64_t now) {
    if (dropped_ == nullptr) {
        return;
    }
    if (const auto files = readAll(drop_, now)) {
        if (wl_data_offer_get_version(dropped_) >= WL_DATA_OFFER_FINISH_SINCE_VERSION) {
            wl_data_offer_finish(dropped_);
        }
        takeFiles(*files);
    }
    if (!drop_) {
        forgetOffer(std::exchange(dropped_, nullptr));
    }
}

void WaylandWindow::destroyClipboard() noexcept {
    for (const ClipboardCopy& copy : copies_) {
        close(copy.fd);
    }
    copies_.clear();
    if (paste_) {
        close(paste_->fd);
        paste_.reset();
    }
    if (drop_) {
        close(drop_->fd);
        drop_.reset();
    }
    destroyIf(dataSource_, wl_data_source_destroy);
    for (const DataOffer& entry : dataOffers_) {
        wl_data_offer_destroy(entry.offer);
    }
    dataOffers_.clear();
    selection_ = nullptr;
    dragged_ = nullptr;
    dropped_ = nullptr;
    if (dataDevice_ != nullptr) {
        if (wl_data_device_get_version(dataDevice_) >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION) {
            wl_data_device_release(dataDevice_);
        } else {
            wl_data_device_destroy(dataDevice_);
        }
        dataDevice_ = nullptr;
    }
    destroyIf(dataDeviceManager_, wl_data_device_manager_destroy);
}

} // namespace kagami::platform::detail
