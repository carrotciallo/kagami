// SPDX-License-Identifier: Apache-2.0
// UI tools: the live UI tree, and activating one of its nodes (docs/ui.md §6.6).
#include "tools.hpp"

#include <string>
#include <string_view>

namespace kagami::agent_mcp {
namespace {

using render_2d::UiKind;

constexpr std::string_view kNoUi = "this session has no UI";

/// The kind's name in UI documents.
[[nodiscard]] const char* kindName(UiKind kind) {
    switch (kind) {
    case UiKind::Box:
        return "box";
    case UiKind::Text:
        return "text";
    case UiKind::Image:
        return "image";
    case UiKind::Button:
        return "button";
    case UiKind::Toggle:
        return "toggle";
    case UiKind::Slider:
        return "slider";
    case UiKind::TextField:
        return "text_field";
    case UiKind::List:
        return "list";
    case UiKind::Scroll:
        return "scroll";
    }
    return "";
}

void addString(yyjson_mut_doc* doc, yyjson_mut_val* obj, const char* key, std::string_view text) {
    yyjson_mut_obj_add_strncpy(doc, obj, key, text.data(), text.size());
}

[[nodiscard]] yyjson_mut_val* nodeJson(yyjson_mut_doc* doc, const render_2d::UiTree& tree,
                                       render_2d::UiNodeId id) {
    const render_2d::UiNodeDesc& desc = *tree.describe(id);
    yyjson_mut_val* obj = yyjson_mut_obj(doc);
    addString(doc, obj, "id", desc.id);
    if (const auto* parent = tree.describe(tree.parent(id)); parent != nullptr) {
        addString(doc, obj, "parent", parent->id);
    }
    yyjson_mut_obj_add_str(doc, obj, "kind", kindName(desc.kind));
    if (desc.purpose == platform::TextInputPurpose::Password) {
        yyjson_mut_obj_add_bool(doc, obj, "password", true);
    } else if (!desc.text.empty() || desc.kind == UiKind::TextField) {
        addString(doc, obj, "text", desc.text);
    }
    if (desc.kind == UiKind::Toggle) {
        yyjson_mut_obj_add_bool(doc, obj, "value", desc.value != 0.0F);
    } else if (desc.kind == UiKind::Slider) {
        yyjson_mut_obj_add_real(doc, obj, "value", desc.value);
    }
    yyjson_mut_obj_add_bool(doc, obj, "visible", tree.visible(id));
    if (!tree.enabled(id)) {
        yyjson_mut_obj_add_bool(doc, obj, "disabled", true);
    }
    if (const auto rect = tree.rect(id)) {
        yyjson_mut_obj_add_val(doc, obj, "rect",
                               json::array(doc, {rect->x, rect->y, rect->width, rect->height}));
    }
    return obj;
}

} // namespace

ToolOutput Session::describeUi() const {
    if (targets_.ui == nullptr) {
        return toolError(kNoUi);
    }
    const render_2d::UiTree& tree = targets_.ui->tree();
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_val* nodes = yyjson_mut_arr(d);
    for (const render_2d::UiNodeId id : tree.nodes()) {
        yyjson_mut_arr_append(nodes, nodeJson(d, tree, id));
    }
    yyjson_mut_obj_add_val(d, root, "nodes", nodes);
    if (const auto* focused = tree.describe(tree.focused()); focused != nullptr) {
        addString(d, root, "focused", focused->id);
    }
    return toolResult(d, root);
}

ToolOutput Session::activateUi(const ToolCall& call) const {
    if (targets_.ui == nullptr) {
        return toolError(kNoUi);
    }
    const std::string_view id = json::requireString(call.args, "id");
    if (targets_.world->transactionOpen()) {
        return toolError("a rollback could not undo UI input; commit or roll back first");
    }
    if (auto activated = targets_.ui->activate(id); !activated) {
        return toolError(activated.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    addString(doc.get(), root, "id", id);
    yyjson_mut_obj_add_uint(doc.get(), root, "tick", targets_.world->tickIndex());
    return toolResult(doc.get(), root);
}

} // namespace kagami::agent_mcp
