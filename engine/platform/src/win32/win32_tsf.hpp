// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/platform/input.hpp>
#include <kagami/platform/window.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
// msctf.h depends on the Win32 types declared by windows.h.
// clang-format off
#include <windows.h>
#include <msctf.h>
// clang-format on
#include <wrl/client.h>

#include <memory>
#include <vector>

namespace kagami::platform::detail {

class TextStore;

/// The window's document in the Text Services Framework. Belongs to the thread of the window.
class TextServices {
public:
    /// Null if the framework is not available on this thread.
    [[nodiscard]] static std::unique_ptr<TextServices> create(HWND window);

    TextServices(const TextServices&) = delete;
    TextServices& operator=(const TextServices&) = delete;
    TextServices(TextServices&&) = delete;
    TextServices& operator=(TextServices&&) = delete;
    ~TextServices();

    /// Gives the document to the window, or takes it away and drops an unfinished composition.
    void setActive(bool active);

    /// The window got the keyboard focus. The framework does not follow by itself if it had not yet
    /// noticed that the focus was gone, as on a busy machine.
    void focusGained();

    /// Where candidate windows go, in client pixels.
    void setCursorRect(const TextInputRect& rect);

    /// The window moved: candidate windows have to follow.
    void windowMoved();

    /// What text services changed since the last call, in order.
    [[nodiscard]] std::vector<TextInputEvent> takeChanges();

private:
    explicit TextServices(HWND window);
    [[nodiscard]] bool initialize();

    HWND window_;
    bool comInitialized_ = false;
    bool activated_ = false;
    bool active_ = false;
    Microsoft::WRL::ComPtr<ITfThreadMgr> manager_;
    Microsoft::WRL::ComPtr<ITfDocumentMgr> document_;
    /// Without a context, so text services do nothing. Has the focus while the window takes no
    /// text: a busy framework keeps `document_` focused if the window has no document at all.
    Microsoft::WRL::ComPtr<ITfDocumentMgr> empty_;
    Microsoft::WRL::ComPtr<ITfContext> context_;
    Microsoft::WRL::ComPtr<TextStore> store_;
};

} // namespace kagami::platform::detail
