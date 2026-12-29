// SPDX-License-Identifier: Apache-2.0
#include "assets_panel.hpp"

#include "icons.hpp"
#include "kit.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <ranges>
#include <utility>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
namespace ui = render_2d;
using ui::UiAlign;
using ui::UiDirection;
using widgets::Kit;
using widgets::Table;

constexpr float kDetailsWidth = 440.0F;
constexpr float kPreview = 176.0F;

struct Kind {
    std::string_view name;
    std::string_view english;
    std::string_view chinese;
    ui::UiIcon icon;
};

const Kind& kindOf(std::string_view name) {
    static const std::array kKinds{
        Kind{"model", "Model", "模型", icons::kModel},
        Kind{"procmesh", "Procedural mesh", "程序化网格", icons::kModel},
        Kind{"material", "Material", "材质", icons::kMaterial},
        Kind{"physics_material", "Physics material", "物理材质", icons::kMaterial},
        Kind{"scene", "Scene", "场景", icons::kPrefab},
        Kind{"texture", "Texture", "贴图", icons::kImage},
        Kind{"light_profile", "Light profile", "光域网", icons::kSpot},
        Kind{"sound", "Sound", "音频", icons::kSound},
        Kind{"script", "Script", "脚本", icons::kDocument},
        Kind{"animgraph", "Animation graph", "动画图", icons::kChart},
        Kind{"sequence", "Sequence", "时间线", icons::kChart},
        Kind{"camera_track", "Camera track", "相机轨道", icons::kCamera},
        Kind{"sound_cue", "Sound cue", "音效", icons::kSound},
        Kind{"music", "Music", "音乐", icons::kSound},
        Kind{"font", "Font", "字体", icons::kDocument},
        Kind{"fontset", "Font set", "字体组", icons::kDocument},
        Kind{"ui", "Interface", "界面", icons::kDocument},
        Kind{"unknown", "Other", "其他", icons::kDocument}};
    for (const Kind& kind : kKinds) {
        if (kind.name == name) {
            return kind;
        }
    }
    return kKinds.back();
}

[[nodiscard]] Table::Key keyOf(const Guid& guid) {
    return guid.high ^ guid.low;
}

[[nodiscard]] std::string lower(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

/// What can stand in a scene, by itself or on an entity.
[[nodiscard]] bool canPlace(std::string_view kind) {
    constexpr std::array<std::string_view, 10> kPlaced{
        "animgraph", "model", "procmesh",  "scene",    "material",
        "script",    "sound", "sound_cue", "sequence", "light_profile"};
    return std::ranges::contains(kPlaced, kind);
}

[[nodiscard]] std::vector<widgets::MenuItem> menuItems(Language language) {
    return {{.id = "asset-open", .title = say(language, "Open", "打开")},
            {.id = "asset-place", .title = say(language, "Put into the scene", "放进场景")},
            {.id = "asset-settings",
             .title = say(language, "Import settings", "导入设置"),
             .separated = true},
            {.id = "asset-uses", .title = say(language, "Find uses", "查找引用")},
            {.id = "asset-replace", .title = say(language, "Replace its uses…", "替换引用…")},
            {.id = "asset-editor",
             .title = say(language, "Open in another program", "用外部程序打开"),
             .separated = true}};
}

} // namespace

ui::UiIcon iconOfKind(std::string_view kind) {
    return kindOf(kind).icon;
}

std::string labelOfKind(std::string_view kind, Language language) {
    const Kind& known = kindOf(kind);
    return editor::say(language, known.english, known.chinese);
}

AssetsPanel::AssetsPanel(ui::UiTree& tree, ui::UiNodeId parent, widgets::Hints& hints,
                         Language language)
    : tree_(&tree), language_(language), menu_(tree, "asset-menu", menuItems(language)) {
    Kit kit(tree);
    const auto panel =
        kit.add(parent, {.id = "assets", .style = {.grow = 1, .direction = UiDirection::Row}});
    const auto left = kit.add(panel, {.id = "assets-left", .style = {.grow = 2}, .width = 1});
    const auto head = kit.add(left, {.id = "assets-head",
                                     .style = {.padding = 8,
                                               .gap = 8,
                                               .direction = UiDirection::Row,
                                               .crossAlign = UiAlign::Center}});
    const auto search = kit.add(head, {.id = "assets-search", .width = 220});
    filter_ = std::make_unique<widgets::SearchField>(tree, search, "assets-filter",
                                                     say("Find by name", "按名称查找"));
    kit.button(head, "assets-kind", say("All kinds", "所有种类"));
    kit.spacer(head, "assets-space");
    kit.number(head, "assets-count", "", theme::kSecondary);
    kit.button(head, "assets-new", say("New material", "新建材质"), widgets::ButtonLook::Normal,
               icons::kAdd);
    hints.add(kit.iconButton(head, "assets-missing", icons::kSearch),
              say("Find references to assets that are not there", "查找失效引用"));
    const auto list = kit.add(left, {.id = "assets-list", .style = {.grow = 1}});
    rows_ = std::make_unique<Table>(
        tree, list,
        Table::Desc{.id = "asset",
                    .columns = {{.title = say("Name", "名称"), .sortable = true},
                                {.title = say("Kind", "种类"), .width = 140, .sortable = true},
                                {.title = say("State", "状态"), .width = 90}},
                    .carries = std::string(kCarriedAsset)});

    const auto about = kit.add(panel, {.id = "asset-about",
                                       .style = {.padding = 12,
                                                 .gap = 12,
                                                 .grow = 1,
                                                 .maxWidth = kDetailsWidth,
                                                 .direction = UiDirection::Row},
                                       .width = 1,
                                       .paint = {.fill = theme::kHeader}});
    kit.add(about, {.kind = ui::UiKind::Image,
                    .id = "asset-preview",
                    .style = {.minWidth = kPreview,
                              .minHeight = kPreview,
                              .maxWidth = kPreview,
                              .maxHeight = kPreview},
                    .width = kPreview,
                    .height = kPreview,
                    .shown = false});
    details_ = kit.add(about, {.id = "asset-details", .style = {.gap = 8, .grow = 1}, .width = 1});
    kit.add(details_, {.kind = ui::UiKind::Text,
                       .id = "asset-name",
                       .textStyle = {theme::kPrimary, theme::kTitleFont},
                       .maxLines = 2});
    kit.text(details_, "asset-kind", "", theme::kSecondary);
    kit.add(details_, {.kind = ui::UiKind::Text,
                       .id = "asset-error",
                       .textStyle = {theme::kDanger, theme::kFont},
                       .maxLines = 6});
    const auto buttons = kit.add(
        details_, {.id = "asset-buttons", .style = {.gap = 8, .direction = UiDirection::Row}});
    kit.button(buttons, "asset-open-button", say("Open", "打开"));
    kit.button(buttons, "asset-place-button", say("Put into the scene", "放进场景"));
    const auto uses = kit.add(details_, {.id = "asset-files", .style = {.grow = 1}});
    kit.text(uses, "asset-files-title", "", theme::kSecondary);
    uses_ = std::make_unique<Table>(
        tree, uses, Table::Desc{.id = "use", .columns = {{}, {.width = 72}}, .header = false});
    showDetails();
}

void AssetsPanel::setSources(std::vector<SourceAsset> sources) {
    sources_ = std::move(sources);
    kinds_.clear();
    for (const SourceAsset& source : sources_) {
        if (!std::ranges::contains(kinds_, source.kind)) {
            kinds_.push_back(source.kind);
        }
    }
    std::ranges::sort(kinds_);
    std::vector<widgets::MenuItem> items{
        {.id = "assets-kind-all", .title = say("All kinds", "所有种类")}};
    for (const std::string& kind : kinds_) {
        items.push_back({.id = "assets-kind-" + kind,
                         .title = labelOfKind(kind, language_),
                         .icon = iconOfKind(kind)});
    }
    if (kindMenu_) {
        kindMenu_->remove();
    }
    kindMenu_.emplace(*tree_, "assets-kinds", items);
    showRows();
    showDetails();
}

void AssetsPanel::showRows() {
    const std::string words = lower(filter_->text());
    std::vector<const SourceAsset*> shown;
    for (const SourceAsset& source : sources_) {
        if ((kind_.empty() || source.kind == kind_) && lower(source.relativePath).contains(words)) {
            shown.push_back(&source);
        }
    }
    if (const auto sort = rows_->sort()) {
        std::ranges::stable_sort(shown, [&](const SourceAsset* a, const SourceAsset* b) {
            const auto& first = sort->descending ? *b : *a;
            const auto& second = sort->descending ? *a : *b;
            return sort->column == 0 ? first.relativePath < second.relativePath
                                     : first.kind < second.kind;
        });
    }
    std::vector<Table::Row> rows;
    rows.reserve(shown.size());
    for (const SourceAsset* source : shown) {
        rows.push_back({.key = keyOf(source->guid),
                        .cells = {source->relativePath, labelOfKind(source->kind, language_),
                                  source->error.empty() ? "" : say("Error", "出错")},
                        .icon = iconOfKind(source->kind)});
    }
    tree_->setText(tree_->find("assets-count"), std::to_string(rows.size()));
    tree_->setText(tree_->find("assets-kind-title"),
                   kind_.empty() ? say("All kinds", "所有种类") : labelOfKind(kind_, language_));
    rows_->setRows(std::move(rows));
}

const SourceAsset* AssetsPanel::selected() const {
    const auto current = rows_->current();
    if (!current) {
        return nullptr;
    }
    const auto found = std::ranges::find(
        sources_, *current, [](const SourceAsset& source) { return keyOf(source.guid); });
    return found == sources_.end() ? nullptr : &*found;
}

const SourceAsset* AssetsPanel::carried(std::string_view node) const {
    const auto found = std::ranges::find(sources_, node, [](const SourceAsset& source) {
        return std::format("asset-{}", keyOf(source.guid));
    });
    return found == sources_.end() ? nullptr : &*found;
}

bool AssetsPanel::update() {
    const bool rows = rows_->update();
    const bool uses = uses_->update();
    return std::exchange(changed_, false) || uses || rows;
}

void AssetsPanel::showDetails() {
    const SourceAsset* asset = selected();
    tree_->setText(tree_->find("asset-name"),
                   asset != nullptr ? asset->relativePath
                                    : say("Drop files here to import them", "拖入文件即可导入"));
    tree_->setText(tree_->find("asset-kind"),
                   asset != nullptr ? labelOfKind(asset->kind, language_) : std::string());
    tree_->setText(tree_->find("asset-error"), asset != nullptr ? asset->error : std::string());
    tree_->setShown(tree_->find("asset-buttons"), asset != nullptr);
    tree_->setEnabled(tree_->find("asset-place-button"), asset != nullptr && canPlace(asset->kind));
    tree_->setShown(tree_->find("asset-files"), !files_.empty());
    changed_ = true;
}

void AssetsPanel::showPreview(const std::string& image) {
    const auto node = tree_->find("asset-preview");
    tree_->setImage(node, image);
    changed_ = true;
    tree_->setShown(node, !image.empty());
}

void AssetsPanel::showUses(std::string title, std::vector<AssetUse> uses) {
    files_ = std::move(uses);
    std::vector<Table::Row> rows;
    rows.reserve(files_.size());
    for (std::size_t i = 0; i < files_.size(); ++i) {
        rows.push_back({.key = i + 1,
                        .cells = {files_[i].file.filename().string(), files_[i].context},
                        .icon = icons::kDocument});
    }
    uses_->setRows(std::move(rows));
    tree_->setText(tree_->find("asset-files-title"), std::move(title));
    showDetails();
}

void AssetsPanel::act(AssetAction::Kind kind) {
    const SourceAsset* asset = selected();
    if (asset != nullptr) {
        actions_.emplace_back(AssetAction{.kind = kind, .asset = asset->guid});
    }
}

bool AssetsPanel::press(std::string_view id) {
    using Kind = AssetAction::Kind;
    if (id == "asset-open" || id == "asset-open-button") {
        act(Kind::Open);
    } else if (id == "asset-place" || id == "asset-place-button") {
        act(Kind::Place);
    } else if (id == "asset-settings") {
        act(Kind::Settings);
    } else if (id == "asset-uses") {
        act(Kind::FindUses);
    } else if (id == "asset-replace") {
        act(Kind::Replace);
    } else if (id == "asset-editor") {
        act(Kind::OpenOutside);
    } else if (id == "assets-missing") {
        actions_.emplace_back(AssetAction{.kind = Kind::FindMissing});
    } else if (id == "assets-new") {
        actions_.emplace_back(AssetAction{.kind = Kind::NewMaterial});
    } else if (id == "assets-kind") {
        if (kindMenu_) {
            kindMenu_->openBelow(tree_->find(id));
        }
    } else {
        return false;
    }
    return true;
}

bool AssetsPanel::handle(const ui::UiEvent& event) {
    if (filter_->handle(event)) {
        showRows();
        return true;
    }
    if (const auto kind = kindMenu_ ? kindMenu_->handle(event) : std::nullopt) {
        constexpr std::string_view kPrefix = "assets-kind-";
        kind_ = *kind == "assets-kind-all" ? std::string() : kind->substr(kPrefix.size());
        showRows();
        return true;
    }
    if (const auto item = menu_.handle(event)) {
        return press(*item);
    }
    if (const auto use = uses_->handle(event)) {
        if (use->change == Table::Change::Open && use->row) {
            actions_.emplace_back(OpenFile{files_.at(*use->row - 1).file});
        }
        return true;
    }
    if (const auto change = rows_->handle(event)) {
        switch (change->change) {
        case Table::Change::Selection:
            files_.clear();
            showDetails();
            break;
        case Table::Change::Open:
            act(AssetAction::Kind::Open);
            break;
        case Table::Change::Menu:
            showDetails();
            menu_.openAtPointer();
            break;
        case Table::Change::Sort:
            showRows();
            break;
        case Table::Change::Move: // They lie where their files lie.
            break;
        }
        return true;
    }
    return event.kind == ui::UiEventKind::Activate && press(event.id);
}

} // namespace kagami::editor
