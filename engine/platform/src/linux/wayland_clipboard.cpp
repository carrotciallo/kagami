// SPDX-License-Identifier: Apache-2.0
// The clipboard over wl_data_device. Its text moves through pipes between the clients: a poll of
// zero timeout before each read and write keeps the frame loop from waiting for the other one.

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
#include <climits>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::platform::detail {
namespace {

/// Best first. The last ones are the names of X11, which Xwayland passes on.
constexpr std::array<const char*, 5> kTextTypes{"text/plain;charset=utf-8", "UTF8_STRING",
                                                "text/plain", "STRING", "TEXT"};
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

} // namespace

void WaylandWindow::createDataDevice() {
    if (seat_ == nullptr || dataDeviceManager_ == nullptr || dataDevice_ != nullptr) {
        return;
    }
    static constexpr wl_data_device_listener kListener{
        .data_offer = [](void* data, wl_data_device*,
                         wl_data_offer* offer) { self(data)->onDataOffer(offer); },
        // Nothing takes drops yet.
        .enter = [](void* data, wl_data_device*, std::uint32_t, wl_surface*, wl_fixed_t, wl_fixed_t,
                    wl_data_offer* offer) { self(data)->dropOffer(offer); },
        .leave = [](void*, wl_data_device*) {},
        .motion = [](void*, wl_data_device*, std::uint32_t, wl_fixed_t, wl_fixed_t) {},
        .drop = [](void*, wl_data_device*) {},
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
                const auto* const known = std::ranges::find(kTextTypes, std::string_view(type));
                if (entry != offers.end() && known != kTextTypes.end()) {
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
    dropOffer(std::exchange(selection_, offer));
}

void WaylandWindow::dropOffer(wl_data_offer* offer) noexcept {
    if (offer != nullptr) {
        std::erase_if(dataOffers_, [&](const DataOffer& entry) { return entry.offer == offer; });
        wl_data_offer_destroy(offer);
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
    std::array<int, 2> ends{};
    if (pipe2(ends.data(), O_CLOEXEC) != 0) {
        logWarn("cannot paste: no pipe");
        return;
    }
    wl_data_offer_receive(selection_, kTextTypes.at(entry->type), ends[1]);
    close(ends[1]); // The request holds its own copy.
    wl_display_flush(display_);
    if (paste_) {
        close(paste_->fd);
    }
    paste_.emplace();
    paste_->fd = ends[0];
    paste_->deadlineNs = monotonicNanoseconds() + kStallNs;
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

    if (!paste_) {
        return;
    }
    std::array<char, 65536> buffer{};
    while (paste_ && ready(paste_->fd, POLLIN)) {
        const ssize_t bytes = read(paste_->fd, buffer.data(), buffer.size());
        if (bytes > 0 && paste_->text.size() < kPasteLimit) {
            paste_->text.append(buffer.data(), static_cast<std::size_t>(bytes));
            paste_->deadlineNs = now + kStallNs;
            continue;
        }
        close(paste_->fd);
        std::string text = std::move(paste_->text);
        paste_.reset();
        if (bytes != 0 || !validUtf8(text)) {
            logWarn("cannot paste: the clipboard is broken, too long or not UTF-8");
            return;
        }
        std::size_t kept = 0;
        for (std::size_t at = 0; at < text.size(); ++at) {
            if (!std::string_view(text).substr(at).starts_with("\r\n")) {
                text[kept++] = text[at];
            }
        }
        text.resize(kept);
        push(PasteEvent{std::move(text)});
    }
    if (paste_ && now > paste_->deadlineNs) {
        logWarn("cannot paste: the owner of the clipboard does not answer");
        close(paste_->fd);
        paste_.reset();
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
    destroyIf(dataSource_, wl_data_source_destroy);
    for (const DataOffer& entry : dataOffers_) {
        wl_data_offer_destroy(entry.offer);
    }
    dataOffers_.clear();
    selection_ = nullptr;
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
