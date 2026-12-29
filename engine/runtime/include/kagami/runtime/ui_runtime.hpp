// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/ui_document.hpp>
#include <kagami/runtime/ui_fonts.hpp>

#include <functional>
#include <set>

namespace kagami::render_2d {
class QuadBatcher;
} // namespace kagami::render_2d

namespace kagami::runtime {

class AssetLibrary;
class World;

/// What the application gives the bindings of UiBindingSource::App and the events of
/// UiDispatchKind::App. The UI calls these at once, also while the world is paused, and the journal
/// does not have them. They may change the UI.
struct UiApp {
    /// std::monostate for an unknown key.
    std::function<UiValue(std::string_view key)> read;
    std::function<void(std::string_view key, const UiValue& value)> write;
    std::function<void(std::string_view name)> call;
};

/// A live UI document. The UI tree is not simulation state and is not needed during replay.
class UiRuntime {
public:
    /// The fonts outlive the UI and stay where they are.
    [[nodiscard]] static Result<UiRuntime> load(std::string_view json, const UiFonts& fonts,
                                                const ActionMap& actions);

    [[nodiscard]] const render_2d::UiTree& tree() const noexcept { return tree_; }
    /// Changes the strings and the font chain. "zh-CN" is "zh" for a document with only that.
    void setLocale(std::string_view locale);
    /// The string `key` in the current locale, or `key` itself without one.
    [[nodiscard]] std::string text(std::string_view key) const;
    /// Before the first syncBindings() of a document that binds the application.
    void setApp(UiApp app) { app_ = std::move(app); }
    /// Gives `batcher` the images of the document that it does not have yet, before the first
    /// draw. One that cannot be read is logged and shows as magenta.
    void loadImages(const AssetLibrary& assets, render_2d::QuadBatcher& batcher) const;
    /// Call before exposing geometry; resize events also update the viewport.
    void layout(platform::ResizeEvent viewport) { tree_.layout(viewport); }
    [[nodiscard]] Result<void> syncBindings(const World& world);
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

    /// Route incoming events before gameplay. Only unconsumed events go to the mapper.
    bool push(ActionMapper& mapper, const platform::WindowEvent& event);
    bool push(ActionMapper& mapper, const platform::GamepadEvent& event);

    /// Focuses node `id` (UiTree::focus).
    bool focus(std::string_view id) { return tree_.focus(tree_.find(id)); }
    /// Activates node `id` (UiTree::activate) for tools. Its events apply in the next applyInput(),
    /// after the input already pending.
    [[nodiscard]] Result<void> activate(std::string_view id);

    /// Use the same action map supplied to load. Run before World::tick at the same
    /// input-clock boundary as ActionMapper::sample.
    /// Applies canonical World commands (including the sampled action state), not UI events.
    [[nodiscard]] Result<void> applyInput(World& world, ActionMapper& mapper,
                                          std::uint64_t tickEndNs);

private:
    struct Pending {
        std::uint64_t timestampNs = 0;
        render_2d::UiEvent event;
    };
    UiRuntime(UiDocument document, const UiFonts& fonts, render_2d::UiTree tree);
    void collect(std::uint64_t timestampNs);
    /// Gives the application its part of an event. True if the world has a part too.
    [[nodiscard]] bool dispatchToApp(const render_2d::UiEvent& event) const;
    [[nodiscard]] const UiBinding* written(const render_2d::UiEvent& event) const;
    [[nodiscard]] Result<void> writeBinding(World& world, const render_2d::UiEvent& event) const;
    [[nodiscard]] Result<void> dispatchEvent(World& world, const ActionMap& map,
                                             const render_2d::UiEvent& event,
                                             ActionState& actions) const;

    const UiFonts* fonts_;
    UiApp app_;
    std::string defaultLocale_;
    std::string locale_;
    std::map<std::string, UiStringTable, std::less<>> locales_;
    std::vector<UiBinding> bindings_;
    std::vector<UiDispatch> dispatch_;
    std::vector<std::pair<render_2d::UiNodeId, std::string>> localized_;
    render_2d::UiTree tree_;
    std::set<std::pair<std::string, std::string>> missingKeys_; ///< Reported: (locale, key).
    std::vector<Pending> pending_;
    /// Presses the UI took: their releases stay from gameplay too, and no others.
    std::set<platform::KeyCode> consumedKeys_;
    std::set<std::pair<std::uint32_t, platform::GamepadButton>> consumedPadButtons_;
};

} // namespace kagami::runtime
