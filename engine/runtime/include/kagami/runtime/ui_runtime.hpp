// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/runtime/actions.hpp>
#include <kagami/runtime/ui_document.hpp>

#include <set>

namespace kagami::runtime {

class World;

/// A live UI document. The UI tree is not simulation state and is not needed during replay.
class UiRuntime {
public:
    [[nodiscard]] static Result<UiRuntime> load(std::string_view json,
                                                const render_2d::FontLibrary& fonts,
                                                std::span<const render_2d::FontId> fallback,
                                                const ActionMap& actions);

    [[nodiscard]] const render_2d::UiTree& tree() const noexcept { return tree_; }
    void setLocale(std::string_view locale);
    /// Call before exposing geometry; resize events also update the viewport.
    void layout(platform::ResizeEvent viewport) { tree_.layout(viewport); }
    [[nodiscard]] Result<void> syncBindings(const World& world);
    [[nodiscard]] std::optional<platform::TextInputState> takeTextInputState();

    /// Route incoming events before gameplay. Only unconsumed events go to the mapper.
    bool push(ActionMapper& mapper, const platform::WindowEvent& event);
    bool push(ActionMapper& mapper, const platform::GamepadEvent& event);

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
    UiRuntime(UiDocument document, render_2d::UiTree tree);
    void collect(std::uint64_t timestampNs);
    [[nodiscard]] Result<void> writeBinding(World& world, const render_2d::UiEvent& event) const;
    [[nodiscard]] Result<void> dispatchEvent(World& world, const ActionMap& map,
                                             const render_2d::UiEvent& event,
                                             ActionState& actions) const;

    std::string defaultLocale_;
    std::map<std::string, UiStringTable, std::less<>> locales_;
    std::vector<UiBinding> bindings_;
    std::vector<UiDispatch> dispatch_;
    std::vector<std::pair<render_2d::UiNodeId, std::string>> localized_;
    render_2d::UiTree tree_;
    std::set<std::string> missingKeys_;
    std::vector<Pending> pending_;
    /// Presses the UI took: their releases stay from gameplay too, and no others.
    std::set<platform::KeyCode> consumedKeys_;
    std::set<std::pair<std::uint32_t, platform::GamepadButton>> consumedPadButtons_;
};

} // namespace kagami::runtime
