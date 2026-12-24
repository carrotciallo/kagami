// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/guid.hpp>
#include <kagami/core/json.hpp>
#include <kagami/runtime/ui_document.hpp>

#include <cmath>
#include <format>
#include <limits>
#include <optional>
#include <set>
#include <tuple>
#include <utility>

namespace kagami::runtime {
namespace {

using namespace render_2d;
using Value = yyjson_val const*;

std::unexpected<Error> invalid(std::string_view path, std::string_view message) {
    return makeError(ErrorCode::InvalidArgument, std::format("{}: {}", path, message));
}

std::string indexed(std::string_view path, std::size_t i) {
    return std::format("{}[{}]", path, i);
}

std::string_view stringView(Value val) {
    return {yyjson_get_str(val), yyjson_get_len(val)};
}

Result<void> object(Value val, const std::string& path,
                    std::initializer_list<std::string_view> fields) {
    if (!yyjson_is_obj(val)) {
        return invalid(path, "expected object");
    }
    if (const auto key = json::unknownKey(val, fields)) {
        return invalid(path + "." + *key, "unknown field");
    }
    std::set<std::string_view> seen;
    Value key = nullptr;
    Value item = nullptr;
    std::size_t i = 0;
    std::size_t size = 0;
    yyjson_obj_foreach(val, i, size, key, item) {
        if (!seen.insert(stringView(key)).second) {
            return invalid(std::format("{}.{}", path, stringView(key)), "duplicate field");
        }
    }
    return {};
}

Result<void> readString(Value val, const std::string& path, std::string& out,
                        bool nonempty = true) {
    if (!yyjson_is_str(val)) {
        return invalid(path, "expected string");
    }
    const auto text = stringView(val);
    if (text.contains('\0') || (nonempty && text.empty())) {
        return invalid(path, nonempty ? "expected a nonempty name without NUL" : "contains NUL");
    }
    out = text;
    return {};
}

Result<void> number(Value val, const std::string& path, float& out, float min = 0.0F,
                    float max = std::numeric_limits<float>::max()) {
    const double n = yyjson_get_num(val);
    if (!yyjson_is_num(val) || !std::isfinite(n) || n < static_cast<double>(min) ||
        n > static_cast<double>(max)) {
        return invalid(path, "expected a number in range");
    }
    out = static_cast<float>(n);
    return {};
}

template <typename T>
Result<void> choice(Value val, const std::string& path, T& out,
                    std::initializer_list<std::pair<std::string_view, T>> options) {
    if (!yyjson_is_str(val)) {
        return invalid(path, "expected string");
    }
    for (const auto& [name, enumValue] : options) {
        if (stringView(val) == name) {
            out = enumValue;
            return {};
        }
    }
    return invalid(path, "unsupported value");
}

template <typename F>
Result<void> optional(Value val, const std::string& path, const char* key, F read) {
    const auto* field = yyjson_obj_get(val, key);
    if (field != nullptr) {
        return read(field, path + "." + key);
    }
    return {};
}

template <typename F>
Result<void> array(Value val, const std::string& path, F read) {
    if (!yyjson_is_arr(val)) {
        return invalid(path, "expected array");
    }
    Value item = nullptr;
    std::size_t i = 0;
    std::size_t count = 0;
    yyjson_arr_foreach(val, i, count, item) {
        if (auto result = read(item, indexed(path, i)); !result) {
            return result;
        }
    }
    return {};
}

/// "#RRGGBB" or "#RRGGBBAA", sRGB.
Result<void> color(Value val, const std::string& path, std::uint32_t& out) {
    constexpr std::string_view kDigits = "0123456789abcdef";
    const std::string_view text = yyjson_is_str(val) ? stringView(val) : std::string_view{};
    bool valid = (text.size() == 7 || text.size() == 9) && text.front() == '#';
    std::uint32_t digits = 0;
    for (const char c : text.substr(valid ? 1 : 0)) {
        const auto digit = kDigits.find(c >= 'A' && c <= 'F' ? static_cast<char>(c + 32) : c);
        valid = valid && digit != std::string_view::npos;
        digits = (digits << 4U) | static_cast<std::uint32_t>(digit & 0xFU);
    }
    if (!valid) {
        return invalid(path, "expected a color like #RRGGBB or #RRGGBBAA");
    }
    out = text.size() == 7 ? (digits << 8U) | 0xFFU : digits;
    return {};
}

Result<void> paint(Value val, const std::string& path, UiPaint& out) {
    if (auto r = object(val, path, {"fill", "border", "accent", "radius", "borderWidth"}); !r) {
        return r;
    }
    const std::array<std::pair<const char*, std::optional<std::uint32_t>*>, 3> colors{
        {{"fill", &out.fill}, {"border", &out.border}, {"accent", &out.accent}}};
    for (const auto& [name, target] : colors) {
        if (auto r = optional(val, path, name,
                              [target](Value item, const std::string& at) {
                                  return color(item, at, target->emplace());
                              });
            !r) {
            return r;
        }
    }
    const std::array<std::pair<const char*, std::optional<float>*>, 2> lengths{
        {{"radius", &out.radius}, {"borderWidth", &out.borderWidth}}};
    for (const auto& [name, target] : lengths) {
        if (auto r = optional(val, path, name,
                              [target](Value item, const std::string& at) {
                                  return number(item, at, target->emplace());
                              });
            !r) {
            return r;
        }
    }
    return {};
}

Result<void> readImage(Value val, const std::string& path, UiNodeDesc& desc) {
    if (auto r = optional(val, path, "image",
                          [&desc](Value field, const std::string& at) -> Result<void> {
                              const auto guid = yyjson_is_str(field) ? parseGuid(stringView(field))
                                                                     : std::optional<Guid>{};
                              if (!guid || guid->isNull()) {
                                  return invalid(at, "expected the GUID of a texture");
                              }
                              desc.image = toString(*guid);
                              return {};
                          });
        !r) {
        return r;
    }
    return optional(val, path, "slice", [&desc](Value field, const std::string& at) {
        std::array<float, 4> edges{};
        if (yyjson_arr_size(field) != edges.size()) {
            return Result<void>(invalid(at, "expected [left, top, right, bottom]"));
        }
        return array(field, at,
                     [&edges, i = std::size_t{0}](Value edge, const std::string& edgePath) mutable {
                         return number(edge, edgePath, edges.at(i++), 0.0F, 16384.0F);
                     })
            .transform([&] { desc.slice = {edges[0], edges[1], edges[2], edges[3]}; });
    });
}

/// "overflow" and "maxLines".
Result<void> readCut(Value val, const std::string& path, UiNodeDesc& desc) {
    bool ellipsis = false;
    if (auto r = optional(val, path, "overflow",
                          [&ellipsis](Value field, const std::string& at) {
                              return choice(field, at, ellipsis,
                                            {{"wrap", false}, {"ellipsis", true}});
                          });
        !r) {
        return r;
    }
    if (ellipsis && desc.kind != UiKind::Text && desc.kind != UiKind::Button) {
        return invalid(path + ".overflow", "an ellipsis requires a text or button");
    }
    desc.maxLines = ellipsis ? 1 : 0;
    return optional(val, path, "maxLines",
                    [&desc, ellipsis](Value field, const std::string& at) -> Result<void> {
                        constexpr std::uint64_t kMost = 1000;
                        if (!ellipsis) {
                            return invalid(at, R"(requires "overflow": "ellipsis")");
                        }
                        if (!yyjson_is_uint(field) || yyjson_get_uint(field) == 0 ||
                            yyjson_get_uint(field) > kMost) {
                            return invalid(at, "expected a whole number from 1 to 1000");
                        }
                        desc.maxLines = static_cast<std::uint32_t>(yyjson_get_uint(field));
                        return {};
                    });
}

/// The parts of a node that only change how it looks, and the text size.
Result<void> readLook(Value val, const std::string& path, UiNodeDesc& desc) {
    if (auto r = optional(
            val, path, "paint",
            [&desc](Value field, const std::string& at) { return paint(field, at, desc.paint); });
        !r) {
        return r;
    }
    if (auto r = optional(val, path, "textColor",
                          [&desc](Value field, const std::string& at) {
                              return color(field, at, desc.textStyle.color);
                          });
        !r) {
        return r;
    }
    if (auto r = optional(val, path, "textSize",
                          [&desc](Value field, const std::string& at) {
                              return number(field, at, desc.textStyle.pixelSize, 1.0F, 1024.0F);
                          });
        !r) {
        return r;
    }
    if (auto r = readImage(val, path, desc); !r) {
        return r;
    }
    return readCut(val, path, desc);
}

Result<void> absoluteStyle(Value item, const std::string& path, UiStyle& out) {
    if (auto r = object(item, path, {"x", "y", "width", "height"}); !r) {
        return r;
    }
    UiRect rect;
    constexpr float kLowest = std::numeric_limits<float>::lowest();
    const std::array fields{std::tuple{"x", &rect.x, kLowest}, std::tuple{"y", &rect.y, kLowest},
                            std::tuple{"width", &rect.width, 0.0F},
                            std::tuple{"height", &rect.height, 0.0F}};
    for (const auto& [name, target, min] : fields) {
        if (auto r = number(yyjson_obj_get(item, name), path + "." + name, *target, min); !r) {
            return r;
        }
    }
    out.absolute = rect;
    return {};
}

Result<void> style(Value val, const std::string& path, UiStyle& out) {
    if (auto r = object(val, path,
                        {"direction", "padding", "gap", "grow", "minWidth", "minHeight", "maxWidth",
                         "maxHeight", "mainAlign", "crossAlign", "absolute"});
        !r) {
        return r;
    }
    const std::array<std::pair<const char*, float*>, 7> numbers{{{"padding", &out.padding},
                                                                 {"gap", &out.gap},
                                                                 {"grow", &out.grow},
                                                                 {"minWidth", &out.minWidth},
                                                                 {"minHeight", &out.minHeight},
                                                                 {"maxWidth", &out.maxWidth},
                                                                 {"maxHeight", &out.maxHeight}}};
    for (const auto& [name, target] : numbers) {
        if (auto r = optional(
                val, path, name,
                [target](Value item, const std::string& at) { return number(item, at, *target); });
            !r) {
            return r;
        }
    }
    if (out.minWidth > out.maxWidth) {
        return invalid(path + ".maxWidth", "smaller than minWidth");
    }
    if (out.minHeight > out.maxHeight) {
        return invalid(path + ".maxHeight", "smaller than minHeight");
    }
    if (auto r = optional(val, path, "direction",
                          [&out](Value item, const std::string& at) {
                              return choice(
                                  item, at, out.direction,
                                  {{"row", UiDirection::Row}, {"column", UiDirection::Column}});
                          });
        !r) {
        return r;
    }
    for (const bool main : {true, false}) {
        if (auto r = optional(val, path, main ? "mainAlign" : "crossAlign",
                              [&out, main](Value item, const std::string& at) {
                                  return choice(item, at, main ? out.mainAlign : out.crossAlign,
                                                {{"start", UiAlign::Start},
                                                 {"center", UiAlign::Center},
                                                 {"end", UiAlign::End},
                                                 {"stretch", UiAlign::Stretch}});
                              });
            !r) {
            return r;
        }
    }
    return optional(val, path, "absolute", [&out](Value item, const std::string& at) {
        return absoluteStyle(item, at, out);
    });
}

constexpr std::array<const char*, 4> kNeighbors{"left", "right", "up", "down"};
struct NodeMeta {
    UiKind kind;
    bool localized;
};
using Nodes = std::map<std::string, NodeMeta, std::less<>>;

Result<void> readNode(Value val, const std::string& path, UiDocumentNode& out, Nodes& ids) {
    if (auto r = object(val, path,
                        {"kind",     "id",        "style",     "width",    "height",    "text",
                         "textKey",  "textAlign", "purpose",   "value",    "rowHeight", "neighbors",
                         "children", "paint",     "textColor", "textSize", "image",     "slice",
                         "font",     "overflow",  "maxLines"});
        !r) {
        return r;
    }
    auto& desc = out.desc;
    if (auto r = choice(yyjson_obj_get(val, "kind"), path + ".kind", desc.kind,
                        {{"box", UiKind::Box},
                         {"text", UiKind::Text},
                         {"image", UiKind::Image},
                         {"button", UiKind::Button},
                         {"toggle", UiKind::Toggle},
                         {"slider", UiKind::Slider},
                         {"text_field", UiKind::TextField},
                         {"list", UiKind::List},
                         {"scroll", UiKind::Scroll}});
        !r) {
        return r;
    }
    if (auto r = readString(yyjson_obj_get(val, "id"), path + ".id", desc.id); !r) {
        return r;
    }
    if (auto r = optional(val, path, "textKey",
                          [&out](Value field, const std::string& at) {
                              return readString(field, at, out.textKey);
                          });
        !r) {
        return r;
    }
    if (auto r = optional(
            val, path, "font",
            [&out](Value field, const std::string& at) { return readString(field, at, out.font); });
        !r) {
        return r;
    }
    if (!ids.emplace(desc.id, NodeMeta{desc.kind, !out.textKey.empty()}).second) {
        return invalid(path + ".id", "duplicate node id");
    }
    if (auto r = optional(val, path, "text",
                          [&desc](Value field, const std::string& at) {
                              return readString(field, at, desc.text, false);
                          });
        !r) {
        return r;
    }
    if (auto r = optional(val, path, "textAlign",
                          [&desc](Value field, const std::string& at) {
                              return choice(field, at, desc.textAlign,
                                            {{"start", TextAlign::Start},
                                             {"center", TextAlign::Center},
                                             {"end", TextAlign::End}});
                          });
        !r) {
        return r;
    }
    if (auto r = readLook(val, path, desc); !r) {
        return r;
    }
    if (auto r = optional(val, path, "purpose",
                          [&desc](Value field, const std::string& at) {
                              using platform::TextInputPurpose;
                              return choice(field, at, desc.purpose,
                                            {{"normal", TextInputPurpose::Normal},
                                             {"password", TextInputPurpose::Password},
                                             {"number", TextInputPurpose::Number}});
                          });
        !r) {
        return r;
    }
    const std::array<std::pair<const char*, float*>, 3> dimensions{
        {{"width", &desc.width}, {"height", &desc.height}, {"rowHeight", &desc.rowHeight}}};
    for (const auto& [name, target] : dimensions) {
        if (auto r = optional(val, path, name,
                              [target](Value field, const std::string& at) {
                                  return number(field, at, *target);
                              });
            !r) {
            return r;
        }
    }
    if (desc.rowHeight <= 0.0F) {
        return invalid(path + ".rowHeight", "expected positive row height");
    }
    if (auto r = optional(val, path, "value",
                          [&desc](Value field, const std::string& at) {
                              return number(field, at, desc.value, 0.0F, 1.0F);
                          });
        !r) {
        return r;
    }
    if (auto r = optional(
            val, path, "style",
            [&desc](Value field, const std::string& at) { return style(field, at, desc.style); });
        !r) {
        return r;
    }
    if (auto r = optional(
            val, path, "neighbors",
            [&out](Value field, const std::string& at) -> Result<void> {
                if (auto valid = object(field, at, {"left", "right", "up", "down"}); !valid) {
                    return valid;
                }
                for (std::size_t i = 0; i < kNeighbors.size(); ++i) {
                    if (auto read = optional(field, at, kNeighbors[i],
                                             [&out, i](Value key, const std::string& keyPath) {
                                                 return readString(key, keyPath, out.neighbors[i]);
                                             });
                        !read) {
                        return read;
                    }
                }
                return {};
            });
        !r) {
        return r;
    }
    return {};
}

struct NodeVisit {
    Value value;
    UiDocumentNode* node;
    std::string path;
    std::size_t depth;
};

Result<void> readTree(Value root, UiDocumentNode& out, Nodes& ids) {
    std::vector<NodeVisit> visits{{root, &out, "$.root", 1U}};
    for (std::size_t i = 0; i < visits.size(); ++i) {
        const auto visit = visits[i];
        if (visit.depth > 128U) {
            return invalid(visit.path, "UI tree exceeds 128 levels");
        }
        if (auto r = readNode(visit.value, visit.path, *visit.node, ids); !r) {
            return r;
        }
        if (auto r = optional(
                visit.value, visit.path, "children",
                [&visit, &visits](Value field, const std::string& at) -> Result<void> {
                    if (!yyjson_is_arr(field)) {
                        return invalid(at, "expected array");
                    }
                    auto& children = visit.node->children;
                    children.resize(yyjson_arr_size(field));
                    return array(field, at,
                                 [&, child = std::size_t{0}](
                                     Value value, const std::string& path) mutable -> Result<void> {
                                     visits.push_back(NodeVisit{value, &children[child], path,
                                                                visit.depth + 1U});
                                     ++child;
                                     return {};
                                 });
                });
            !r) {
            return r;
        }
    }
    for (const auto& visit : visits) {
        for (std::size_t i = 0; i < kNeighbors.size(); ++i) {
            const auto& neighbor = visit.node->neighbors[i];
            if (!neighbor.empty() && !ids.contains(neighbor)) {
                return invalid(std::format("{}.neighbors.{}", visit.path, kNeighbors[i]),
                               "unknown node id");
            }
        }
    }
    return {};
}

bool qualified(std::string_view name) {
    const auto dot = name.rfind('.');
    return dot != std::string_view::npos && dot != 0 && dot + 1U < name.size();
}

Result<void> binding(Value val, const std::string& path, UiBinding& out, const Nodes& ids) {
    if (auto r = object(val, path, {"node", "property", "source", "key", "entity"}); !r) {
        return r;
    }
    if (auto r = readString(yyjson_obj_get(val, "node"), path + ".node", out.node); !r) {
        return r;
    }
    const auto target = ids.find(out.node);
    if (target == ids.end()) {
        return invalid(path + ".node", "unknown node id");
    }
    if (auto r = choice(yyjson_obj_get(val, "property"), path + ".property", out.property,
                        {{"text", UiBindingProperty::Text},
                         {"value", UiBindingProperty::Value},
                         {"shown", UiBindingProperty::Shown}});
        !r) {
        return r;
    }
    if (out.property == UiBindingProperty::Text && target->second.localized) {
        return invalid(path + ".property", "text binding conflicts with textKey");
    }
    if (out.property == UiBindingProperty::Value && target->second.kind != UiKind::Toggle &&
        target->second.kind != UiKind::Slider) {
        return invalid(path + ".property", "value requires a toggle or slider");
    }
    if (auto r = choice(yyjson_obj_get(val, "source"), path + ".source", out.source,
                        {{"ecs", UiBindingSource::Ecs},
                         {"luau", UiBindingSource::Luau},
                         {"app", UiBindingSource::App}});
        !r) {
        return r;
    }
    const auto* entity = yyjson_obj_get(val, "entity");
    if (out.source == UiBindingSource::App) {
        if (entity != nullptr) {
            return invalid(path + ".entity", "values of the application have no entity");
        }
    } else if (auto r = readString(entity, path + ".entity", out.entity); !r) {
        return r;
    }
    if (auto r = readString(yyjson_obj_get(val, "key"), path + ".key", out.key); !r) {
        return r;
    }
    if (out.source == UiBindingSource::Ecs && !qualified(out.key)) {
        return invalid(path + ".key", "expected Component.field");
    }
    if (out.source == UiBindingSource::Luau &&
        (out.key.size() != 1U || out.key.front() < '1' || out.key.front() > '8')) {
        return invalid(path + ".key", "expected a ScriptState slot from 1 to 8");
    }
    return {};
}

Result<void> dispatch(Value val, const std::string& path, UiDispatch& out, const Nodes& ids) {
    if (auto r = object(val, path, {"node", "event", "action", "script", "app"}); !r) {
        return r;
    }
    if (auto r = readString(yyjson_obj_get(val, "node"), path + ".node", out.node); !r) {
        return r;
    }
    if (!ids.contains(out.node)) {
        return invalid(path + ".node", "unknown node id");
    }
    if (auto r = choice(yyjson_obj_get(val, "event"), path + ".event", out.event,
                        {{"activate", UiEventKind::Activate},
                         {"valueChanged", UiEventKind::ValueChanged},
                         {"focusChanged", UiEventKind::FocusChanged},
                         {"submit", UiEventKind::Submit}});
        !r) {
        return r;
    }
    const auto* action = yyjson_obj_get(val, "action");
    const auto* script = yyjson_obj_get(val, "script");
    const auto* app = yyjson_obj_get(val, "app");
    if (int{action != nullptr} + int{script != nullptr} + int{app != nullptr} != 1) {
        return invalid(path, "expected exactly one of action, script or app");
    }
    if (action != nullptr) {
        out.kind = UiDispatchKind::Action;
        return readString(action, path + ".action", out.target);
    }
    if (app != nullptr) {
        out.kind = UiDispatchKind::App;
        return readString(app, path + ".app", out.target);
    }
    out.kind = UiDispatchKind::Script;
    if (auto r = readString(script, path + ".script", out.target); !r) {
        return r;
    }
    if (!qualified(out.target)) {
        return invalid(path + ".script", "expected entity.function");
    }
    return {};
}

template <typename F>
Result<void> namedObject(Value val, const std::string& path, F read) {
    if (!yyjson_is_obj(val)) {
        return invalid(path, "expected object");
    }
    Value key = nullptr;
    Value item = nullptr;
    std::size_t index = 0;
    std::size_t size = 0;
    yyjson_obj_foreach(val, index, size, key, item) {
        const auto name = stringView(key);
        const auto at = std::format("{}[{}]", path, name);
        if (name.empty() || name.contains('\0')) {
            return invalid(at, "expected nonempty key without NUL");
        }
        if (auto result = read(name, item, at); !result) {
            return result;
        }
    }
    return {};
}

Result<void> localeTables(Value val, const std::string& path, UiDocument& out) {
    return namedObject(
        val, path,
        [&out](std::string_view name, Value table, const std::string& at) -> Result<void> {
            auto [it, inserted] = out.locales.try_emplace(std::string(name));
            if (!inserted) {
                return invalid(at, "duplicate locale");
            }
            auto& translations = it->second;
            return namedObject(table, at,
                               [&translations](std::string_view key, Value item,
                                               const std::string& itemPath) -> Result<void> {
                                   auto [entry, unique] =
                                       translations.try_emplace(std::string(key));
                                   if (!unique) {
                                       return invalid(itemPath, "duplicate string key");
                                   }
                                   return readString(item, itemPath, entry->second, false);
                               });
        });
}

} // namespace

Result<UiDocument> parseUiDocument(std::string_view source) {
    const auto parsed = json::read(source);
    if (!parsed) {
        return invalid("$", parsed.error().message);
    }
    const auto* root = yyjson_doc_get_root(parsed->get());
    if (auto r = object(root, "$", {"root", "defaultLocale", "locales", "bindings", "dispatch"});
        !r) {
        return std::unexpected(r.error());
    }
    UiDocument out;
    Nodes ids;
    if (auto r = readTree(yyjson_obj_get(root, "root"), out.root, ids); !r) {
        return std::unexpected(r.error());
    }
    if (auto r = optional(root, "$", "defaultLocale",
                          [&out](Value val, const std::string& path) {
                              return readString(val, path, out.defaultLocale);
                          });
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = optional(
            root, "$", "locales",
            [&out](Value val, const std::string& path) { return localeTables(val, path, out); });
        !r) {
        return std::unexpected(r.error());
    }
    if (!out.defaultLocale.empty() && !out.locales.contains(out.defaultLocale)) {
        return invalid("$.defaultLocale", "unknown locale");
    }
    std::set<std::pair<std::string, UiBindingProperty>> bound;
    if (auto r = optional(
            root, "$", "bindings",
            [&](Value val, const std::string& path) {
                return array(val, path, [&](Value item, const std::string& at) -> Result<void> {
                    auto& next = out.bindings.emplace_back();
                    if (auto result = binding(item, at, next, ids); !result) {
                        return result;
                    }
                    if (next.property == UiBindingProperty::Shown &&
                        next.node == out.root.desc.id) {
                        return invalid(at + ".property", "the root is always shown");
                    }
                    if (!bound.emplace(next.node, next.property).second) {
                        return invalid(at + ".property", "duplicate binding for node property");
                    }
                    return {};
                });
            });
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = optional(root, "$", "dispatch",
                          [&](Value val, const std::string& path) {
                              return array(val, path, [&](Value item, const std::string& at) {
                                  return dispatch(item, at, out.dispatch.emplace_back(), ids);
                              });
                          });
        !r) {
        return std::unexpected(r.error());
    }
    return out;
}

} // namespace kagami::runtime
