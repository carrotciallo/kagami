// SPDX-License-Identifier: Apache-2.0
// Dear ImGui context, platform input and widgets of the debug overlay.
#include "overlay_internal.hpp"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <memory>
#include <type_traits>

namespace kagami::render_2d {
namespace {

using platform::KeyCode;

/// ImGui's key of each KeyCode, in KeyCode order.
constexpr auto kKeys = std::to_array<ImGuiKey>(
    {ImGuiKey_None,      ImGuiKey_A,          ImGuiKey_B,           ImGuiKey_C,
     ImGuiKey_D,         ImGuiKey_E,          ImGuiKey_F,           ImGuiKey_G,
     ImGuiKey_H,         ImGuiKey_I,          ImGuiKey_J,           ImGuiKey_K,
     ImGuiKey_L,         ImGuiKey_M,          ImGuiKey_N,           ImGuiKey_O,
     ImGuiKey_P,         ImGuiKey_Q,          ImGuiKey_R,           ImGuiKey_S,
     ImGuiKey_T,         ImGuiKey_U,          ImGuiKey_V,           ImGuiKey_W,
     ImGuiKey_X,         ImGuiKey_Y,          ImGuiKey_Z,           ImGuiKey_0,
     ImGuiKey_1,         ImGuiKey_2,          ImGuiKey_3,           ImGuiKey_4,
     ImGuiKey_5,         ImGuiKey_6,          ImGuiKey_7,           ImGuiKey_8,
     ImGuiKey_9,         ImGuiKey_Escape,     ImGuiKey_Enter,       ImGuiKey_Tab,
     ImGuiKey_Space,     ImGuiKey_Backspace,  ImGuiKey_Insert,      ImGuiKey_Delete,
     ImGuiKey_Home,      ImGuiKey_End,        ImGuiKey_PageUp,      ImGuiKey_PageDown,
     ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow,     ImGuiKey_DownArrow,
     ImGuiKey_Minus,     ImGuiKey_Equal,      ImGuiKey_LeftBracket, ImGuiKey_RightBracket,
     ImGuiKey_Backslash, ImGuiKey_Semicolon,  ImGuiKey_Apostrophe,  ImGuiKey_GraveAccent,
     ImGuiKey_Comma,     ImGuiKey_Period,     ImGuiKey_Slash,       ImGuiKey_CapsLock,
     ImGuiKey_LeftShift, ImGuiKey_RightShift, ImGuiKey_LeftCtrl,    ImGuiKey_RightCtrl,
     ImGuiKey_LeftAlt,   ImGuiKey_RightAlt,   ImGuiKey_LeftSuper,   ImGuiKey_RightSuper,
     ImGuiKey_F1,        ImGuiKey_F2,         ImGuiKey_F3,          ImGuiKey_F4,
     ImGuiKey_F5,        ImGuiKey_F6,         ImGuiKey_F7,          ImGuiKey_F8,
     ImGuiKey_F9,        ImGuiKey_F10,        ImGuiKey_F11,         ImGuiKey_F12});
static_assert(kKeys.size() == static_cast<std::size_t>(KeyCode::Count));
static_assert(kKeys[static_cast<std::size_t>(KeyCode::Escape)] == ImGuiKey_Escape);
static_assert(kKeys[static_cast<std::size_t>(KeyCode::Comma)] == ImGuiKey_Comma);
static_assert(kKeys[static_cast<std::size_t>(KeyCode::F12)] == ImGuiKey_F12);

/// ImGui's mouse button; -1 for the ones it has no number for.
int mouseButton(platform::MouseButton button) {
    using platform::MouseButton;
    switch (button) {
    case MouseButton::Left:
        return ImGuiMouseButton_Left;
    case MouseButton::Right:
        return ImGuiMouseButton_Right;
    case MouseButton::Middle:
        return ImGuiMouseButton_Middle;
    case MouseButton::Back:
        return 3;
    case MouseButton::Forward:
        return 4;
    case MouseButton::Other:
        return -1;
    }
    return -1;
}

} // namespace

DebugOverlay::Impl::Impl(rhi::Device& gpu)
    : device(&gpu), context(ImGui::CreateContext()), uploads(gpu, "debug_overlay") {
    ImGui::SetCurrentContext(context);
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendFlags = ImGuiBackendFlags_RendererHasTextures;
    io.BackendPlatformUserData = this;
    io.Fonts->AddFontDefaultVector(); // The automatic choice cannot follow a scale change.
    ImGui::GetPlatformIO().Platform_SetImeDataFn =
        [](ImGuiContext* /*context*/, ImGuiViewport* /*viewport*/, ImGuiPlatformImeData* data) {
            auto& self = *static_cast<Impl*>(ImGui::GetIO().BackendPlatformUserData);
            self.textInput = {};
            self.textInput.enabled = data->WantTextInput;
            if (data->WantTextInput) {
                self.textInput.cursorRect = {
                    .x = static_cast<std::int32_t>(data->InputPos.x),
                    .y = static_cast<std::int32_t>(data->InputPos.y),
                    .width = 1,
                    .height = static_cast<std::int32_t>(std::ceil(data->InputLineHeight))};
            }
            self.textInputChanged = true;
        };
}

DebugOverlay::Impl::~Impl() {
    ImGui::SetCurrentContext(context);
    for (ImTextureData* texture : ImGui::GetPlatformIO().Textures) {
        texture->SetTexID(ImTextureID_Invalid);
        texture->SetStatus(ImTextureStatus_Destroyed);
    }
    ImGui::GetIO().BackendPlatformUserData = nullptr;
    ImGui::DestroyContext(context);
    for (const auto& [id, texture] : textures) {
        device->destroyTexture(texture.handle);
    }
    device->destroySampler(sampler);
    device->destroyPipeline(pipeline);
}

void DebugOverlay::Impl::key(const platform::KeyEvent& event) {
    if (event.key == KeyCode::Unknown) {
        return;
    }
    keys.set(static_cast<std::size_t>(event.key), event.pressed);
    const auto held = [this](KeyCode left, KeyCode right) {
        return keys.test(static_cast<std::size_t>(left)) ||
               keys.test(static_cast<std::size_t>(right));
    };
    ImGuiIO& io = ImGui::GetIO();
    io.AddKeyEvent(ImGuiMod_Ctrl, held(KeyCode::LeftControl, KeyCode::RightControl));
    io.AddKeyEvent(ImGuiMod_Shift, held(KeyCode::LeftShift, KeyCode::RightShift));
    io.AddKeyEvent(ImGuiMod_Alt, held(KeyCode::LeftAlt, KeyCode::RightAlt));
    io.AddKeyEvent(ImGuiMod_Super, held(KeyCode::LeftSuper, KeyCode::RightSuper));
    io.AddKeyEvent(kKeys.at(static_cast<std::size_t>(event.key)), event.pressed);
}

DebugOverlay::DebugOverlay(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DebugOverlay::~DebugOverlay() = default;

Result<std::unique_ptr<DebugOverlay>> DebugOverlay::create(rhi::Device& device,
                                                           std::string_view shaderDirectory) {
    auto impl = std::make_unique<Impl>(device);
    if (auto created = impl->createPipeline(shaderDirectory); !created) {
        return std::unexpected(created.error());
    }
    return std::unique_ptr<DebugOverlay>(new DebugOverlay(std::move(impl)));
}

bool DebugOverlay::push(const platform::WindowEventPayload& event) {
    impl_->bind();
    ImGuiIO& io = ImGui::GetIO();
    return std::visit(
        [&](const auto& data) {
            using T = std::remove_cvref_t<decltype(data)>;
            if constexpr (std::is_same_v<T, platform::FocusEvent>) {
                if (!data.focused) {
                    impl_->keys.reset();
                }
                io.AddFocusEvent(data.focused);
                return false;
            } else if constexpr (std::is_same_v<T, platform::KeyEvent>) {
                impl_->key(data);
                return data.pressed && io.WantCaptureKeyboard;
            } else if constexpr (std::is_same_v<T, platform::KeyRepeatEvent>) {
                return io.WantCaptureKeyboard; // ImGui repeats held keys itself.
            } else if constexpr (std::is_same_v<T, platform::TextEvent>) {
                io.AddInputCharactersUTF8(data.utf8.data());
                return io.WantTextInput;
            } else if constexpr (std::is_same_v<T, platform::TextInputEvent>) {
                // ImGui shows no preedit, and gives the input method no text to delete.
                if (const auto* commit = std::get_if<platform::Commit>(&data.change)) {
                    io.AddInputCharactersUTF8(commit->utf8.c_str());
                }
                return io.WantTextInput;
            } else if constexpr (std::is_same_v<T, platform::MouseMoveEvent>) {
                io.AddMousePosEvent(static_cast<float>(data.x), static_cast<float>(data.y));
                return false;
            } else if constexpr (std::is_same_v<T, platform::MouseButtonEvent>) {
                if (const int button = mouseButton(data.button); button >= 0) {
                    io.AddMouseButtonEvent(button, data.pressed);
                }
                return data.pressed && io.WantCaptureMouse;
            } else if constexpr (std::is_same_v<T, platform::ScrollEvent>) {
                io.AddMouseWheelEvent(static_cast<float>(data.dx), static_cast<float>(data.dy));
                return io.WantCaptureMouse;
            } else {
                return false;
            }
        },
        event);
}

std::optional<platform::TextInputState> DebugOverlay::takeTextInputState() {
    return std::exchange(impl_->textInputChanged, false) ? std::optional(impl_->textInput)
                                                         : std::nullopt;
}

void DebugOverlay::begin(platform::ResizeEvent viewport, float seconds) {
    KAGAMI_ASSERT(viewport.scale > 0.0, "content scale must be positive");
    impl_->bind();
    if (viewport.scale != impl_->scale) {
        impl_->scale = viewport.scale;
        ImGuiStyle style;
        ImGui::StyleColorsDark(&style);
        style.ScaleAllSizes(static_cast<float>(viewport.scale));
        style.FontScaleDpi = static_cast<float>(viewport.scale);
        ImGui::GetStyle() = style;
    }
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = {static_cast<float>(viewport.width), static_cast<float>(viewport.height)};
    io.DeltaTime = std::max(seconds, 1e-6F); // ImGui needs time to pass.
    ImGui::NewFrame();
}

bool DebugOverlay::beginWindow(const char* title, float width, float height) {
    impl_->bind();
    const auto scale = static_cast<float>(impl_->scale);
    ImGui::SetNextWindowPos({16.0F * scale, 16.0F * scale}, ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize({width * scale, height * scale}, ImGuiCond_FirstUseEver);
    return ImGui::Begin(title);
}

void DebugOverlay::endWindow() {
    impl_->bind();
    ImGui::End();
}

bool DebugOverlay::section(const char* title) {
    impl_->bind();
    return ImGui::CollapsingHeader(title, ImGuiTreeNodeFlags_DefaultOpen);
}

void DebugOverlay::text(std::string_view text) {
    impl_->bind();
    ImGui::TextUnformatted(std::to_address(text.begin()), std::to_address(text.end()));
}

void DebugOverlay::table(const char* id, std::span<const Row> rows) {
    impl_->bind();
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg)) {
        return;
    }
    for (const Row& row : rows) {
        ImGui::TableNextColumn();
        text(row.name);
        ImGui::TableNextColumn();
        text(row.value);
    }
    ImGui::EndTable();
}

void DebugOverlay::plot(const char* caption, std::span<const float> values, float maximum) {
    impl_->bind();
    ImGui::PushID(caption);
    ImGui::PlotLines("##plot", values.data(), static_cast<int>(values.size()), 0, caption, 0.0F,
                     maximum, {-FLT_MIN, 48.0F * static_cast<float>(impl_->scale)});
    ImGui::PopID();
}

bool DebugOverlay::input(const char* hint, std::span<char> text) {
    impl_->bind();
    ImGui::PushID(hint);
    ImGui::SetNextItemWidth(-FLT_MIN);
    const bool changed = ImGui::InputTextWithHint("##input", hint, text.data(), text.size());
    ImGui::PopID();
    return changed;
}

} // namespace kagami::render_2d
