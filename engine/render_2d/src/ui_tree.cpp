// SPDX-License-Identifier: Apache-2.0
#include "ui_internal.hpp"

#include <kagami/core/error.hpp>

#include <algorithm>
#include <utility>

namespace kagami::render_2d {

UiTree::Impl::Impl(const FontLibrary& fontLibrary, std::span<const FontId> chain,
                   std::uint32_t capacity)
    : fonts(&fontLibrary), fallback(chain.begin(), chain.end()), nodes(capacity) {}

UiTree::UiTree(const FontLibrary& fonts, std::span<const FontId> fallback, std::uint32_t capacity,
               std::optional<FontId> numbers)
    : impl_(std::make_unique<Impl>(fonts, fallback, capacity)) {
    impl_->numbers = numbers;
}

UiTree::~UiTree() = default;
UiTree::UiTree(UiTree&&) noexcept = default;
UiTree& UiTree::operator=(UiTree&&) noexcept = default;

Result<UiNodeId> UiTree::add(UiNodeId parent, UiNodeDesc desc) {
    if (desc.id.empty() || impl_->ids.contains(desc.id)) {
        return makeError(ErrorCode::InvalidArgument, "UI node id must be nonempty and unique");
    }
    auto* parentNode = impl_->nodes.get(parent);
    if ((parent.isValid() && parentNode == nullptr) ||
        (!parent.isValid() && impl_->root.isValid())) {
        return makeError(ErrorCode::InvalidArgument,
                         "UI node needs a live parent or an empty tree");
    }
    if (parentNode == nullptr && !desc.shown) {
        return makeError(ErrorCode::InvalidArgument, "the root UI node is always shown");
    }
    UiNodeRecord node{.desc = std::move(desc), .parent = parent};
    if (node.desc.kind == UiKind::TextField) {
        node.field.emplace(node.desc.text, node.desc.purpose);
    }
    node.on = node.desc.value;
    auto id = impl_->nodes.emplace(std::move(node));
    if (!id) {
        return id;
    }
    impl_->ids.emplace(impl_->nodes.get(*id)->desc.id, *id);
    if (parentNode != nullptr) {
        parentNode->children.push_back(*id);
        impl_->dirty(parent);
    } else {
        impl_->root = *id;
    }
    return id;
}

void UiTree::Impl::dirty(UiNodeId id) {
    while (auto* node = nodes.get(id)) {
        node->dirty = true;
        node->measured = {};
        id = node->parent;
    }
}

void UiTree::Impl::release(UiNodeId id) {
    std::erase_if(popups, [&](const Popup& popup) { return within(popup.id, id); });
    letGo(id);
}

void UiTree::Impl::letGo(UiNodeId id) {
    if (within(focus, id)) {
        setFocus({});
    }
    if (within(hover, id)) {
        hover = {};
    }
    if (within(capture, id)) {
        capture = {};
        dragging = false;
    }
    if (within(target, id) || !capture.isValid()) {
        target = {};
    }
}

bool UiTree::Impl::within(UiNodeId id, UiNodeId ancestor) const {
    while (id.isValid() && id != ancestor) {
        const auto* node = nodes.get(id);
        id = node == nullptr ? UiNodeId{} : node->parent;
    }
    return id.isValid();
}

void UiTree::Impl::erase(UiNodeId id) {
    release(id);
    std::vector pending{id};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto& node = *nodes.get(current);
        pending.insert(pending.end(), node.children.begin(), node.children.end());
        ids.erase(node.desc.id);
        nodes.remove(current);
    }
}

bool UiTree::remove(UiNodeId id) {
    const auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    const auto parent = node->parent;
    if (auto* p = impl_->nodes.get(parent)) {
        std::erase(p->children, id);
        std::erase(p->laidOut, id);
        impl_->dirty(parent);
    } else {
        impl_->root = {};
    }
    impl_->erase(id);
    return true;
}

UiNodeId UiTree::find(std::string_view id) const {
    const auto it = impl_->ids.find(std::string(id));
    return it == impl_->ids.end() ? UiNodeId{} : it->second;
}

const UiNodeDesc* UiTree::describe(UiNodeId id) const {
    const auto* node = impl_->nodes.get(id);
    return node == nullptr ? nullptr : &node->desc;
}

std::vector<UiNodeId> UiTree::nodes() const {
    std::vector<UiNodeId> order;
    order.reserve(impl_->ids.size());
    std::vector pending{impl_->root};
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (const auto* node = impl_->nodes.get(id)) {
            order.push_back(id);
            pending.insert(pending.end(), node->children.rbegin(), node->children.rend());
        }
    }
    return order;
}

UiNodeId UiTree::parent(UiNodeId id) const {
    const auto* node = impl_->nodes.get(id);
    return node == nullptr ? UiNodeId{} : node->parent;
}

UiNodeId UiTree::root() const {
    return impl_->root;
}

bool UiTree::enabled(UiNodeId id) const {
    return impl_->enabled(id);
}

bool UiTree::setStyle(UiNodeId id, const UiStyle& style) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    if (node->desc.style != style) {
        node->desc.style = style;
        impl_->dirty(id);
    }
    return true;
}

bool UiTree::setText(UiNodeId id, std::string text) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    if (node->desc.text != text) {
        node->desc.text = std::move(text);
        node->shapedScale = 0.0;
        if (node->field) {
            node->field->setText(node->desc.text);
            impl_->refreshText(*node);
        }
        impl_->dirty(id);
        if (id == impl_->focus) {
            impl_->textStateDirty = true;
        }
    }
    return true;
}

bool UiTree::setTextColor(UiNodeId id, std::uint32_t color) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    if (node->desc.textStyle.color != color) {
        node->desc.textStyle.color = color;
        if (uiShowsText(node->desc)) {
            node->shapedScale = 0.0;
            impl_->dirty(id);
        }
    }
    return true;
}

bool UiTree::setPaint(UiNodeId id, const UiPaint& paint) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.paint = paint;
    return true;
}

bool UiTree::setShadow(UiNodeId id, const UiShadow& shadow) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.shadow = shadow;
    return true;
}

bool UiTree::setIcon(UiNodeId id, UiIcon icon) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.icon = icon;
    return true;
}

bool UiTree::setImage(UiNodeId id, std::string image) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.image = std::move(image);
    return true;
}

bool UiTree::setPlots(UiNodeId id, std::vector<UiPlot> plots) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.plots = std::move(plots);
    return true;
}

bool UiTree::setLines(UiNodeId id, std::vector<UiLine> lines) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->desc.lines = std::move(lines);
    return true;
}

float UiTree::scale() const {
    return static_cast<float>(impl_->viewport.scale);
}

std::optional<FontId> UiTree::numberFont() const {
    return impl_->numbers;
}

void UiTree::setFallback(std::span<const FontId> fallback) {
    impl_->fallback.assign(fallback.begin(), fallback.end());
    for (const UiNodeId id : nodes()) {
        auto* node = impl_->nodes.get(id);
        if (uiShowsText(node->desc)) {
            node->shapedScale = 0.0;
            impl_->dirty(id);
        }
    }
}

bool UiTree::setValue(UiNodeId id, float value) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr ||
        (node->desc.kind != UiKind::Slider && node->desc.kind != UiKind::Toggle)) {
        return false;
    }
    node->desc.value = node->desc.kind == UiKind::Toggle ? static_cast<float>(value != 0.0F)
                                                         : std::clamp(value, 0.0F, 1.0F);
    impl_->animate(id);
    return true;
}

bool UiTree::setShown(UiNodeId id, bool shown) {
    if (impl_->nodes.get(id) == nullptr || id == impl_->root) {
        return false;
    }
    impl_->show(id, shown);
    return true;
}

void UiTree::Impl::show(UiNodeId id, bool shown) {
    auto& node = *nodes.get(id);
    if (node.desc.shown == shown) {
        return;
    }
    node.desc.shown = shown;
    dirty(id);
    if (shown && node.desc.transition > 0.0F) {
        node.appeared = 0.0F;
        animate(id);
    }
    if (!shown) {
        std::erase(nodes.get(node.parent)->laidOut, id);
        release(id);
    }
}

bool UiTree::setEnabled(UiNodeId id, bool enabled) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    if (std::exchange(node->desc.enabled, enabled) && !enabled) {
        impl_->letGo(id);
    }
    return true;
}

bool UiTree::setNeighbor(UiNodeId id, UiNav direction, UiNodeId neighbor) {
    auto* node = impl_->nodes.get(id);
    if (node == nullptr) {
        return false;
    }
    node->neighbors[static_cast<std::size_t>(direction)] = neighbor;
    return true;
}

const TextLayout* UiTree::textLayout(UiNodeId id) const {
    const auto* node = impl_->nodes.get(id);
    return node != nullptr && node->paragraph ? &*node->paragraph : nullptr;
}

const platform::Preedit* UiTree::preedit(UiNodeId id) const {
    const auto* node = impl_->nodes.get(id);
    return node != nullptr && node->field ? &node->field->preedit() : nullptr;
}

UiNodeId UiTree::focused() const {
    return impl_->focus;
}
UiNodeId UiTree::hovered() const {
    return impl_->hover;
}
UiNodeId UiTree::captured() const {
    return impl_->capture;
}
UiNodeId UiTree::dropTarget() const {
    return impl_->target;
}
void UiTree::setPointerFocusRing(bool shown) {
    impl_->pointerRing = shown;
}
std::size_t UiTree::lastLayoutVisits() const {
    return impl_->visits;
}
std::size_t UiTree::lastLayoutShapes() const {
    return impl_->shapes;
}

std::vector<UiEvent> UiTree::takeEvents() {
    return std::exchange(impl_->events, {});
}

std::optional<platform::TextInputState> UiTree::takeTextInputState() {
    if (!std::exchange(impl_->textStateDirty, false)) {
        return std::nullopt;
    }
    if (auto* node = impl_->nodes.get(impl_->focus); node != nullptr && node->field) {
        if (node->dirty || !node->paragraph) {
            impl_->refreshText(*node);
        }
        const TextLayout empty;
        const auto origin = impl_->textOrigin(*node);
        return node->field->state(node->paragraph ? *node->paragraph : empty, origin.x, origin.y);
    }
    return platform::TextInputState{};
}

} // namespace kagami::render_2d
