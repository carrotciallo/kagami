// SPDX-License-Identifier: Apache-2.0
#include "properties.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace kagami::widgets {
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using ui::UiNodeId;

namespace {

constexpr float kLabelWidth = 84.0F;

template <typename... F>
struct Match : F... { // NOLINT(misc-multiple-inheritance): the usual set of overloads.
    using F::operator()...;
};

/// Whether the editor of one can show the other.
bool sameEditor(const PropertyValue& a, const PropertyValue& b) {
    if (a.index() != b.index()) {
        return false;
    }
    if (const auto* numbers = std::get_if<Numbers>(&a)) {
        Numbers other = std::get<Numbers>(b);
        const bool count = other.values.size() == numbers->values.size();
        other.values = numbers->values;
        return count && other == *numbers;
    }
    const auto* option = std::get_if<Option>(&a);
    return option == nullptr || option->options == std::get<Option>(b).options;
}

std::string shownText(const PropertyValue& value, std::uint32_t mixed) {
    return mixed != 0 ? std::string(kMixed) : std::get<std::string>(value);
}

} // namespace

bool isStep(const ui::UiEvent& event, const PropertyEdit& edit) {
    return event.kind == ui::UiEventKind::Drag || event.kind == ui::UiEventKind::Point ||
           (event.kind == ui::UiEventKind::ValueChanged && edit.value &&
            std::holds_alternative<Color>(*edit.value));
}

bool endsSteps(const ui::UiEvent& event) {
    using Kind = ui::UiEventKind;
    return event.kind != Kind::Drag && event.kind != Kind::Point &&
           event.kind != Kind::ValueChanged && event.kind != Kind::Closed;
}

PropertyGrid::PropertyGrid(ui::UiTree& tree, UiNodeId parent, std::string id)
    : tree_(&tree), id_(std::move(id)),
      list_(Kit(tree).add(parent, {.kind = ui::UiKind::Scroll,
                                   .id = id_,
                                   .style = {.grow = 1},
                                   .paint = {.thumb = theme::kThumb}})) {}

std::string PropertyGrid::nodeId(std::string_view id) const {
    return std::format("{}-{}", id_, id);
}

PropertyGrid::Section PropertyGrid::addSection(const std::string& id) {
    Kit kit(*tree_);
    const std::string name = nodeId(id);
    Section section{
        .id = id, .node = kit.add(list_, {.id = name + "-section"}), .body = {}, .lines = {}};
    const auto header = kit.add(section.node, {.kind = ui::UiKind::Button,
                                               .id = name,
                                               .style = {.paddingX = 8,
                                                         .gap = 6,
                                                         .direction = UiDirection::Row,
                                                         .crossAlign = UiAlign::Center},
                                               .height = theme::kMenuRow,
                                               .paint = {.fill = theme::kSection,
                                                         .accent = theme::kAccent,
                                                         .radius = 0.0F,
                                                         .hover = theme::kRaised},
                                               .transition = theme::kFade});
    kit.icon(header, name + "-icon", icons::kOpen);
    kit.text(header, name + "-title", "", theme::kPrimary);
    kit.spacer(header, name + "-space");
    kit.iconButton(header, name + "-remove", icons::kClose);
    section.body = kit.add(section.node, {.id = name + "-body",
                                          .style = {.padding = 8, .paddingX = 4, .gap = 5},
                                          .transition = theme::kFade});
    return section;
}

PropertyGrid::Editor PropertyGrid::addEditor(UiNodeId parent, const std::string& id,
                                             const PropertyValue& value) {
    Kit kit(*tree_);
    return std::visit(
        Match{[&](bool on) -> Editor {
                  const auto node = kit.toggle(parent, id, on);
                  return Toggle{.node = node,
                                .mixed = kit.text(parent, id + "-mixed", std::string(kMixed),
                                                  theme::kPrimary)};
              },
              [&](const Numbers& numbers) -> Editor {
                  VectorField field(*tree_, parent,
                                    {.id = id,
                                     .label = {},
                                     .unit = numbers.unit,
                                     .step = numbers.step,
                                     .decimals = numbers.decimals,
                                     .least = numbers.least,
                                     .most = numbers.most,
                                     .relative = numbers.relative,
                                     .adaptive = numbers.adaptive},
                                    numbers.values.size(), numbers.labels);
                  return field;
              },
              [&](const Option& option) -> Editor {
                  const auto cell =
                      kit.add(parent, {.id = id + "-cell", .style = {.grow = 1}, .width = 1});
                  return Select(*tree_, cell, id, option.options, option.selected);
              },
              [&](const Color& color) -> Editor { return ColorField(*tree_, parent, id, color); },
              [&](const std::string& text) -> Editor {
                  const auto cell =
                      kit.add(parent, {.id = id + "-cell", .style = {.grow = 1}, .width = 1});
                  return Text{kit.field(cell, id, text)};
              },
              [&](const Reference&) -> Editor {
                  const auto button = kit.add(parent, {.kind = ui::UiKind::Button,
                                                       .id = id,
                                                       .style = {.paddingX = 6,
                                                                 .gap = 6,
                                                                 .grow = 1,
                                                                 .direction = UiDirection::Row,
                                                                 .crossAlign = UiAlign::Center},
                                                       .width = 1,
                                                       .height = theme::kRow,
                                                       .paint = {.fill = theme::kField,
                                                                 .accent = theme::kAccent,
                                                                 .radius = theme::kRadius,
                                                                 .hover = theme::kRaised},
                                                       .transition = theme::kFade});
                  const auto icon = kit.icon(button, id + "-icon", {});
                  const auto name = kit.add(button, {.kind = ui::UiKind::Text,
                                                     .id = id + "-name",
                                                     .style = {.grow = 1},
                                                     .width = 1,
                                                     .textStyle = {theme::kPrimary, theme::kFont},
                                                     .maxLines = 1});
                  kit.icon(button, id + "-open", icons::kSearch);
                  return Link{.node = button, .icon = icon, .name = name};
              }},
        value);
}

PropertyGrid::Line PropertyGrid::addLine(UiNodeId body, const Property& property) {
    Kit kit(*tree_);
    const std::string id = nodeId(property.id);
    const auto node = kit.add(
        body, {.id = id + "-row",
               .style = {.gap = 5, .direction = UiDirection::Row, .crossAlign = UiAlign::Center},
               .height = theme::kRow});
    const auto label = kit.add(node, {.kind = ui::UiKind::Text,
                                      .id = id + "-label",
                                      .width = kLabelWidth,
                                      .text = property.label,
                                      .textStyle = {theme::kSecondary, theme::kFont},
                                      .maxLines = 1});
    const auto field = kit.add(node, {.id = id + "-field",
                                      .style = {.gap = 5,
                                                .grow = 1,
                                                .direction = UiDirection::Row,
                                                .crossAlign = UiAlign::Center},
                                      .width = 1,
                                      .height = theme::kRow});
    auto editor = addEditor(field, id, property.value);
    // Keeps its room, or the fields would move with the first change.
    const auto slot = kit.add(node, {.id = id + "-slot", .width = 18, .height = theme::kRow});
    const auto revert = kit.add(slot, {.kind = ui::UiKind::Button,
                                       .id = id + "-revert",
                                       .height = theme::kRow,
                                       .textStyle = {theme::kSecondary},
                                       .paint = {.fill = 0U,
                                                 .accent = theme::kAccent,
                                                 .radius = theme::kRadius,
                                                 .hover = theme::kRaised},
                                       .icon = icons::kRevert,
                                       .iconSize = 13,
                                       .transition = theme::kFade,
                                       .shown = false});
    Line line{.id = property.id,
              .value = property.value,
              .node = node,
              .label = label,
              .revert = revert,
              .editor = std::move(editor)};
    showValue(line, property.value, property.mixed);
    return line;
}

void PropertyGrid::removeLine(Line& line) {
    // Menus and pickers are not in the row.
    if (auto* select = std::get_if<Select>(&line.editor)) {
        select->remove();
    } else if (auto* color = std::get_if<ColorField>(&line.editor)) {
        color->remove();
    }
    tree_->remove(line.node);
}

void PropertyGrid::showValue(Line& line, const PropertyValue& value, std::uint32_t mixed) {
    const bool same = line.value == value && line.mixed == mixed;
    line.value = value;
    line.mixed = mixed;
    std::visit(
        Match{[&](Toggle& toggle) {
                  tree_->setValue(toggle.node, std::get<bool>(value) ? 1.0F : 0.0F);
                  tree_->setShown(toggle.mixed, mixed != 0);
              },
              [&](VectorField& field) { field.set(std::get<Numbers>(value).values, mixed); },
              [&](Select& select) { select.set(std::get<Option>(value).selected, mixed != 0); },
              [&](ColorField& color) { color.set(std::get<Color>(value), mixed != 0); },
              [&](Text& text) {
                  // Else it is being typed, unless the value changed below it.
                  if (tree_->focused() != text.node || !same) {
                      tree_->setText(text.node, shownText(value, mixed));
                  }
              },
              [&](Link& link) {
                  const auto& reference = std::get<Reference>(value);
                  tree_->setText(link.name, mixed != 0 ? std::string(kMixed) : reference.name);
                  tree_->setIcon(link.icon, reference.icon);
                  tree_->setShown(link.icon, mixed == 0 && !reference.icon.empty());
              }},
        line.editor);
}

void PropertyGrid::fillSection(Section& section, const PropertySection& from) {
    std::vector<Line> lines;
    std::vector<UiNodeId> order;
    for (const Property& property : from.properties) {
        const auto old = std::ranges::find(section.lines, property.id, &Line::id);
        if (old != section.lines.end() && sameEditor(old->value, property.value)) {
            lines.push_back(std::move(*old));
            section.lines.erase(old);
            showValue(lines.back(), property.value, property.mixed);
        } else {
            if (old != section.lines.end()) { // Its ids are needed again.
                removeLine(*old);
                section.lines.erase(old);
            }
            lines.push_back(addLine(section.body, property));
        }
        const Line& line = lines.back();
        tree_->setText(line.label, property.label);
        tree_->setShown(line.revert, property.changed);
        tree_->setEnabled(line.node, property.enabled);
        order.push_back(line.node);
    }
    for (Line& gone : section.lines) {
        removeLine(gone);
    }
    section.lines = std::move(lines);
    tree_->setOrder(section.body, order);
    const std::string name = nodeId(section.id);
    const bool open = from.title.empty() || !closed_.contains(section.id);
    tree_->setShown(tree_->find(name), !from.title.empty());
    tree_->setShown(tree_->find(name + "-remove"), from.removable);
    tree_->setText(tree_->find(name + "-title"), from.title);
    tree_->setIcon(tree_->find(name + "-icon"), open ? icons::kOpen : icons::kClosed);
    tree_->setShown(section.body, open);
}

void PropertyGrid::show(const std::vector<PropertySection>& sections) {
    std::vector<Section> next;
    std::vector<UiNodeId> order;
    // First those that go, as a property may have moved to another section.
    std::erase_if(sections_, [&](Section& section) {
        const auto kept = std::ranges::find(sections, section.id, &PropertySection::id);
        std::erase_if(section.lines, [&](Line& line) {
            const bool gone = kept == sections.end() ||
                              !std::ranges::contains(kept->properties, line.id, &Property::id);
            if (gone) {
                removeLine(line);
            }
            return gone;
        });
        if (kept == sections.end()) {
            tree_->remove(section.node);
        }
        return kept == sections.end();
    });
    for (const PropertySection& from : sections) {
        const auto old = std::ranges::find(sections_, from.id, &Section::id);
        if (old != sections_.end()) {
            next.push_back(std::move(*old));
            sections_.erase(old);
        } else {
            next.push_back(addSection(from.id));
        }
        fillSection(next.back(), from);
        order.push_back(next.back().node);
    }
    sections_ = std::move(next);
    tree_->setOrder(list_, order);
}

std::optional<PropertyEdit> PropertyGrid::edited(Line& line, const ui::UiEvent& event) {
    const auto to = [&](PropertyValue value) {
        return std::optional(PropertyEdit{.id = line.id, .value = std::move(value)});
    };
    return std::visit(Match{[&](Toggle& toggle) -> std::optional<PropertyEdit> {
                                if (event.kind != ui::UiEventKind::ValueChanged ||
                                    tree_->find(event.id) != toggle.node) {
                                    return std::nullopt;
                                }
                                return to(std::get<bool>(event.value));
                            },
                            [&](VectorField& field) -> std::optional<PropertyEdit> {
                                const auto part = field.handle(event);
                                if (!part) {
                                    return std::nullopt;
                                }
                                Numbers numbers = std::get<Numbers>(line.value);
                                const double before = numbers.values[*part];
                                numbers.values = field.values();
                                const double moved = numbers.values[*part] - before;
                                auto edit = to(std::move(numbers));
                                edit->part = *part;
                                if (event.kind == ui::UiEventKind::Drag) {
                                    edit->moved = moved;
                                }
                                return edit;
                            },
                            [&](Select& select) -> std::optional<PropertyEdit> {
                                if (!select.handle(event)) {
                                    return std::nullopt;
                                }
                                Option option = std::get<Option>(line.value);
                                option.selected = select.selected();
                                return to(std::move(option));
                            },
                            [&](ColorField& color) -> std::optional<PropertyEdit> {
                                return color.handle(event) ? to(color.color()) : std::nullopt;
                            },
                            [&](Text& text) -> std::optional<PropertyEdit> {
                                const bool left = event.kind == ui::UiEventKind::FocusChanged &&
                                                  !std::get<bool>(event.value);
                                const bool done = left || event.kind == ui::UiEventKind::Submit;
                                if (!done || tree_->find(event.id) != text.node) {
                                    return std::nullopt;
                                }
                                std::string typed = tree_->describe(text.node)->text;
                                return typed == shownText(line.value, line.mixed)
                                           ? std::nullopt
                                           : to(std::move(typed));
                            },
                            [&](Link& link) -> std::optional<PropertyEdit> {
                                return event.kind == ui::UiEventKind::Activate &&
                                               tree_->find(event.id) == link.node
                                           ? to(line.value)
                                           : std::nullopt;
                            }},
                      line.editor);
}

std::optional<PropertyEdit> PropertyGrid::handleLine(Line& line, const ui::UiEvent& event) {
    if (event.kind == ui::UiEventKind::Activate && tree_->find(event.id) == line.revert) {
        return PropertyEdit{.id = line.id};
    }
    auto edit = edited(line, event);
    if (edit && edit->value) {
        line.value = *edit->value;
        if (!edit->moved) { // It is one value for all now.
            line.mixed &= std::holds_alternative<Numbers>(line.value) ? ~(1U << edit->part) : 0U;
        }
    }
    return edit;
}

void PropertyGrid::fold(const Section& section) {
    const bool open = closed_.erase(section.id) != 0;
    if (!open) {
        closed_.insert(section.id);
    }
    tree_->setShown(section.body, open);
    tree_->setIcon(tree_->find(nodeId(section.id) + "-icon"), open ? icons::kOpen : icons::kClosed);
}

std::optional<PropertyEdit> PropertyGrid::handle(const ui::UiEvent& event) {
    if (!event.id.starts_with(id_)) {
        return std::nullopt;
    }
    for (Section& section : sections_) {
        if (event.kind == ui::UiEventKind::Activate && event.id == nodeId(section.id)) {
            fold(section);
            return std::nullopt;
        }
        if (event.kind == ui::UiEventKind::Activate && event.id == nodeId(section.id) + "-remove") {
            return PropertyEdit{.id = section.id};
        }
        for (Line& line : section.lines) {
            if (auto edit = handleLine(line, event)) {
                return edit;
            }
        }
    }
    return std::nullopt;
}

bool PropertyGrid::cancel() {
    for (Section& section : sections_) {
        for (Line& line : section.lines) {
            auto* field = std::get_if<VectorField>(&line.editor);
            if (field != nullptr && field->cancel()) {
                return true;
            }
        }
    }
    return false;
}

bool PropertyGrid::edit(std::string_view id) {
    for (const Section& section : sections_) {
        for (const Line& line : section.lines) {
            const auto* text = std::get_if<Text>(&line.editor);
            if (line.id == id && text != nullptr) {
                return tree_->focus(text->node) && tree_->selectAll(text->node);
            }
        }
    }
    return false;
}

void PropertyGrid::reveal(std::string_view section, float scale) {
    const auto found = std::ranges::find(sections_, section, &Section::id);
    if (found == sections_.end()) {
        return;
    }
    const auto first = tree_->rect(sections_.front().node);
    const auto wanted = tree_->rect(found->node);
    if (first && wanted) {
        tree_->setScroll(list_, (wanted->y - first->y) / scale);
    }
}

float PropertyGrid::height() const {
    if (sections_.empty()) {
        return 0.0F;
    }
    const auto first = tree_->rect(sections_.front().node);
    const auto last = tree_->rect(sections_.back().node);
    return first && last ? last->y + last->height - first->y : 0.0F;
}

} // namespace kagami::widgets
