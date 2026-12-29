// SPDX-License-Identifier: Apache-2.0
#include "document_panel.hpp"

#include "assets_panel.hpp"
#include "icons.hpp"
#include "json_text.hpp"
#include "kit.hpp"
#include "parse_number.hpp"

#include <kagami/core/hash.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <span>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;
namespace theme = widgets::theme;
namespace ui = render_2d;
using ui::UiDirection;
using ui::UiEventKind;
using widgets::Kit;
using widgets::Table;

constexpr float kPicture = 192.0F;
constexpr std::string_view kLocale = "document-locale-";
constexpr std::string_view kLocales = "/locales";

[[nodiscard]] Table::Key keyOf(std::string_view place) {
    return hash64(std::as_bytes(std::span(place)));
}

[[nodiscard]] std::size_t indexOf(std::string_view place) {
    return app::parseNumber<std::size_t>(json_place::nameOf(place)).value_or(0);
}

/// Of an element of a list of keys.
[[nodiscard]] double timeOf(const std::string& keys, std::size_t index) {
    const std::string time = jsonAt(keys, json_place::within("", index) + "/time").value_or("0");
    return app::parseNumber<double>(time).value_or(0.0);
}

[[nodiscard]] bool holdsMany(const DocType* type) {
    return type != nullptr &&
           (type->kind == DocType::Kind::List || type->kind == DocType::Kind::Map);
}

} // namespace

DocumentPanel::DocumentPanel(ui::UiTree& tree, ui::UiNodeId parent, widgets::Hints& hints,
                             Language language)
    : tree_(&tree), language_(language) {
    Kit kit(tree);
    const auto panel = kit.add(parent, {.id = "document", .style = {.grow = 1}});
    addHead(panel, hints);
    kit.add(panel, {.kind = ui::UiKind::Text,
                    .id = "document-problem",
                    .style = {.paddingX = 12},
                    .textStyle = {theme::kDanger, theme::kFont},
                    .maxLines = 2,
                    .shown = false});
    const auto body = kit.add(
        panel, {.id = "document-body", .style = {.grow = 1, .direction = UiDirection::Row}});
    const auto parts = kit.add(body, {.id = "document-parts",
                                      .style = {.grow = 2, .minWidth = 150, .maxWidth = 360},
                                      .width = 1});
    addPartBar(parts, hints);
    const auto list = kit.add(parts, {.id = "document-part-list", .style = {.grow = 1}});
    parts_ = std::make_unique<Table>(
        tree, list, Table::Desc{.id = "part", .columns = {{}}, .header = false, .tree = true});
    const auto fields = kit.add(body, {.id = "document-fields",
                                       .style = {.grow = 3, .minWidth = 200, .maxWidth = 560},
                                       .width = 1});
    grid_ = std::make_unique<widgets::PropertyGrid>(tree, fields, "member");
    const auto view =
        kit.add(body, {.id = "document-view",
                       .style = {.padding = 8, .grow = 3, .crossAlign = ui::UiAlign::Center},
                       .width = 1});
    kit.button(view, "document-listen", say("Play", "播放"), widgets::ButtonLook::Normal,
               icons::kPlay);
    kit.add(view,
            {.id = "document-locales",
             .style = {.gap = 4, .direction = UiDirection::Row, .crossAlign = ui::UiAlign::Center},
             .height = 30,
             .shown = false});
    kit.text(tree.find("document-locales"), "document-locales-title",
             say("Shown over the scene in", "叠加预览语言"), theme::kSecondary);
    kit.add(view, {.kind = ui::UiKind::Image,
                   .id = "document-picture",
                   .width = kPicture,
                   .height = kPicture,
                   .shown = false});
    const auto sequence =
        kit.add(body, {.id = "document-sequence", .style = {.grow = 6}, .width = 1});
    sequence_ = std::make_unique<SequenceView>(tree, sequence, hints, language);
    const auto graph = kit.add(body, {.id = "document-graph", .style = {.grow = 6}, .width = 1});
    graph_ = std::make_unique<GraphView>(tree, graph, language);
    reload();
}

void DocumentPanel::addHead(ui::UiNodeId panel, widgets::Hints& hints) {
    Kit kit(*tree_);
    const auto head = kit.add(panel, {.id = "document-head",
                                      .style = {.padding = 8,
                                                .gap = 4,
                                                .direction = UiDirection::Row,
                                                .crossAlign = ui::UiAlign::Center}});
    kit.button(head, "document-tabs", "");
    kit.add(head, {.id = "document-modified", .width = 6, .height = 6});
    const auto button = [&](const std::string& id, ui::UiIcon icon, std::string hint) {
        hints.add(kit.iconButton(head, id, icon), std::move(hint));
    };
    button("document-undo", icons::kRevert, say("Undo", "撤销"));
    button("document-redo", icons::kRedo, say("Redo", "重做"));
    button("document-save", icons::kSave, say("Save", "保存"));
    kit.spacer(head, "document-space");
    kit.button(head, "document-close", say("Close", "关闭"));
}

void DocumentPanel::addPartBar(ui::UiNodeId parts, widgets::Hints& hints) {
    Kit kit(*tree_);
    const auto bar = kit.add(parts, {.id = "document-part-bar",
                                     .style = {.paddingX = 8,
                                               .gap = 4,
                                               .direction = UiDirection::Row,
                                               .crossAlign = ui::UiAlign::Center},
                                     .height = 34});
    const auto button = [&](const std::string& id, ui::UiIcon icon, std::string hint) {
        hints.add(kit.iconButton(bar, id, icon), std::move(hint));
    };
    button("document-add", icons::kAdd, say("Add an entry", "添加条目"));
    button("document-up", icons::kUp, say("Move up", "上移"));
    button("document-down", icons::kOpen, say("Move down", "下移"));
    button("document-remove", icons::kClose, say("Remove", "移除"));
    kit.field(kit.add(bar, {.id = "document-name-cell", .style = {.grow = 1}, .width = 1}),
              "document-name", "", say("Name of a new entry", "新条目的名称"));
}

void DocumentPanel::setDocuments(const OpenDocuments& documents) {
    documents_ = &documents;
    reload();
}

void DocumentPanel::setSources(std::vector<SourceAsset> sources) {
    sources_ = std::move(sources);
    reload();
}

std::string DocumentPanel::titleOf(const SourceDocument& open) const {
    const std::string name = open.path().filename().string();
    return open.isMeta() ? name.substr(0, name.find(".meta.json")) + say(": settings", "：导入设置")
                         : name;
}

void DocumentPanel::showTabs() {
    std::vector<widgets::MenuItem> items;
    for (std::size_t i = 0; documents_ != nullptr && i < documents_->all.size(); ++i) {
        const SourceDocument& open = documents_->all[i];
        items.push_back({.id = std::format("document-tab-{}", i),
                         .title = titleOf(open) + (open.document().modified() ? " *" : ""),
                         .icon = iconOfKind(open.kind())});
    }
    if (tabs_) {
        tabs_->remove();
        tabs_.reset();
    }
    if (!items.empty()) {
        tabs_ = std::make_unique<widgets::Menu>(*tree_, "document-tab-list", items);
    }
}

void DocumentPanel::showHead() {
    const SourceDocument* open = shown();
    const auto enable = [&](std::string_view id, bool on) {
        tree_->setEnabled(tree_->find(id), on);
    };
    tree_->setText(tree_->find("document-tabs-title"),
                   open != nullptr ? titleOf(*open) : say("No document", "没有打开的文档"));
    tree_->setPaint(tree_->find("document-modified"),
                    {.fill = open != nullptr && open->document().modified() ? theme::kAccent : 0U,
                     .radius = 3.0F});
    const std::string problem = open != nullptr ? open->document().problem() : std::string();
    tree_->setText(tree_->find("document-problem"), problem);
    tree_->setShown(tree_->find("document-problem"), !problem.empty());
    enable("document-tabs", open != nullptr);
    enable("document-undo", open != nullptr && open->document().canUndo());
    enable("document-redo", open != nullptr && open->document().canRedo());
    enable("document-save", open != nullptr && open->document().modified() && problem.empty());
    enable("document-close", open != nullptr);

    const std::string_view above = json_place::parentOf(place_);
    const DocType* parent =
        open != nullptr && !place_.empty() ? typeAt(open->type(), above) : nullptr;
    const DocType* type = open != nullptr ? typeAt(open->type(), place_) : nullptr;
    const auto isMap = [](const DocType* each) {
        return each != nullptr && each->kind == DocType::Kind::Map;
    };
    // The name of what is selected, or of what comes into it.
    tree_->setShown(tree_->find("document-name-cell"), isMap(type) || isMap(parent));
    const auto name = tree_->find("document-name");
    if (tree_->focused() != name) {
        tree_->setText(name, isMap(parent) && !isMap(type) ? json_place::nameOf(place_) : "");
    }
    enable("document-add", target().has_value());
    const DocField* field = open != nullptr ? fieldAt(open->type(), place_) : nullptr;
    const bool there = open != nullptr && jsonAt(open->document().text(), place_).has_value();
    const bool extra = type != nullptr && type->kind == DocType::Kind::Object && field != nullptr &&
                       field->key != "root";
    enable("document-remove", there && (holdsMany(parent) || extra));
    const bool list = parent != nullptr && parent->kind == DocType::Kind::List;
    enable("document-up", list && indexOf(place_) != 0);
    enable("document-down",
           list && jsonAt(open->document().text(), json_place::within(above, indexOf(place_) + 1)));
}

void DocumentPanel::showParts() {
    const SourceDocument* open = shown();
    if (open == nullptr) {
        rows_.clear();
        parts_->setRows({});
        grid_->show({});
        showLocales();
        return;
    }
    const std::string& text = open->document().text();
    const DocumentView view = viewOf(*open, text);
    rows_ = view.rows(titleOf(*open));
    // What is gone leaves the selection to what it was in.
    while (!std::ranges::contains(rows_, place_, &DocumentRow::place)) {
        place_ = json_place::parentOf(place_);
    }
    std::vector<Table::Row> rows;
    rows.reserve(rows_.size());
    for (const DocumentRow& row : rows_) {
        rows.push_back({.key = keyOf(row.place), .cells = {row.title}, .level = row.level});
    }
    parts_->setRows(std::move(rows));
    const Table::Key key = keyOf(place_);
    parts_->mark(std::span(&key, 1));
    grid_->show(view.sections(place_));
    showLocales();
    if (shows("sequence")) {
        sequence_->show(lanesOf(rows_, text), place_);
    }
    if (shows("animgraph")) {
        graph_->show(graphOf(text), place_);
    }
}

bool DocumentPanel::shows(std::string_view kind) const {
    const SourceDocument* open = shown();
    return open != nullptr && open->kind() == kind && !open->isMeta();
}

void DocumentPanel::reload(std::optional<std::string> place) {
    if (place) {
        place_ = std::move(*place);
    }
    showParts();
    if (place && !rows_.empty()) {
        parts_->select(keyOf(place_));
    }
    showHead();
    showTabs();
    tree_->setShown(tree_->find("document-view"), !shows("sequence") && !shows("animgraph"));
    tree_->setShown(tree_->find("document-graph"), shows("animgraph"));
    const bool sounds =
        shows("sound_cue") || shows("music") || (shown() != nullptr && shown()->kind() == "sound");
    tree_->setShown(tree_->find("document-listen"), sounds);
    tree_->setShown(tree_->find("document-sequence"), shows("sequence"));
    changed_ = true;
}

void DocumentPanel::select(std::string place) {
    place_ = std::move(place);
    showParts();
    parts_->select(keyOf(place_));
    showHead();
    changed_ = true;
}

void DocumentPanel::showTime(double seconds, bool running) {
    running_ = running;
    sequence_->setTime(seconds, running);
    changed_ = true;
}

void DocumentPanel::showState(std::optional<std::size_t> state) {
    graph_->setLive(state);
}

void DocumentPanel::showListening(bool playing) {
    if (std::exchange(listening_, playing) != playing) {
        tree_->setIcon(tree_->find("document-listen-icon"), playing ? icons::kStop : icons::kPlay);
        tree_->setText(tree_->find("document-listen-title"),
                       playing ? say("Stop", "停止") : say("Play", "播放"));
        changed_ = true;
    }
}

void DocumentPanel::showLocales() {
    const SourceDocument* open = shown();
    std::vector<std::string> names;
    if (open != nullptr && shows("ui")) {
        names = namesIn(jsonAt(open->document().text(), kLocales).value_or("{}"));
    }
    if (names != locales_) {
        Kit kit(*tree_);
        for (const std::string& name : locales_) {
            tree_->remove(tree_->find(std::string(kLocale) + name));
        }
        for (const std::string& name : names) {
            const std::string id = std::string(kLocale) + name;
            kit.text(kit.row(tree_->find("document-locales"), id), id + "-title", name);
        }
        locales_ = std::move(names);
    }
    if (place_.starts_with(json_place::within(kLocales, ""))) {
        const std::string within = place_.substr(kLocales.size());
        locale_ = json_place::nameOf(within.substr(0, within.find('/', 1)));
    }
    if (!std::ranges::contains(locales_, locale_)) {
        const auto first = open != nullptr && !locales_.empty()
                               ? jsonAt(open->document().text(), "/defaultLocale")
                               : std::nullopt;
        locale_ = fromJsonString(first.value_or("")).value_or("");
    }
    for (const std::string& name : locales_) {
        Kit(*tree_).setRowFill(tree_->find(std::string(kLocale) + name),
                               name == locale_ ? theme::kSelected : 0U);
    }
    tree_->setShown(tree_->find("document-locales"), !locales_.empty());
}

void DocumentPanel::connect(const std::string& from, const std::string& to) {
    const std::string list = "/transitions";
    const SourceDocument& open = *shown();
    const std::string& text = open.document().text();
    const std::string fresh = freshElement(*typeAt(open.type(), list), text, list);
    const std::size_t count = namesIn(jsonAt(text, list).value_or("[]")).size();
    change(
        {.name = say("Add a transition", "添加过渡")},
        [=](const DocumentView&, const std::string& now) {
            return withValue(fresh, "/from", toJsonString(from))
                .and_then(
                    [&](const std::string& one) { return withValue(one, "/to", toJsonString(to)); })
                .and_then(
                    [&](const std::string& one) { return withElement(now, list, count, one); });
        },
        json_place::within(list, count));
}

void DocumentPanel::handleSequence(const SequenceView::Event& event) {
    using Kind = SequenceView::Event::Kind;
    switch (event.kind) {
    case Kind::Select:
        ++drag_;
        select(event.place);
        return;
    case Kind::Move:
        change({.name = say("Move a key", "移动关键帧"), .group = drag_},
               [event](const DocumentView&, const std::string& text) {
                   return withValue(text, event.place + "/time", std::format("{:.9g}", event.time));
               });
        return;
    case Kind::Scrub:
        actions_.emplace_back(Rehearse{.time = event.time});
        return;
    case Kind::Play:
        actions_.emplace_back(Rehearse{.time = event.time, .run = !running_});
        return;
    }
}

void DocumentPanel::change(EditInfo info, Change change, std::optional<std::string> select) {
    const SourceDocument* open = shown();
    actions_.emplace_back(
        DocumentEdit{.info = std::move(info),
                     .change =
                         [type = &open->type(), sources = sources_, language = language_,
                          change = std::move(change)](const std::string& text) {
                             return change(DocumentView(*type, text, sources, language), text);
                         },
                     .select = std::move(select)});
}

std::optional<DocumentPanel::Target> DocumentPanel::target() const {
    const SourceDocument* open = shown();
    if (open == nullptr) {
        return std::nullopt;
    }
    const auto end = [&](std::string list) {
        const auto json = jsonAt(open->document().text(), list);
        return Target{.list = std::move(list), .index = json ? namesIn(*json).size() : 0};
    };
    const DocType* type = typeAt(open->type(), place_);
    if (holdsMany(type)) {
        return end(place_);
    }
    if (type->kind == DocType::Kind::Object) {
        for (const DocField& field : type->fields) {
            if (field.type->element == type) { // Its own kind goes into it.
                return end(json_place::within(place_, field.key));
            }
        }
    }
    const std::string_view above = json_place::parentOf(place_);
    if (place_.empty() || !holdsMany(typeAt(open->type(), above))) {
        return std::nullopt;
    }
    return Target{.list = std::string(above), .index = indexOf(place_) + 1};
}

void DocumentPanel::add() {
    const auto to = target();
    if (!to) {
        return;
    }
    const SourceDocument& open = *shown();
    const std::string& text = open.document().text();
    const DocType& list = *typeAt(open.type(), to->list);
    std::string value = freshElement(list, text, to->list);
    const EditInfo info{.name = say("Add an entry", "添加条目")};
    if (list.kind == DocType::Kind::List && shows("sequence") && jsonAt(value, "/time")) {
        // As the key before it, where the time line stands.
        const std::string keys = jsonAt(text, to->list).value_or("[]");
        const std::size_t count = namesIn(keys).size();
        std::size_t index = 0;
        while (index < count && timeOf(keys, index) <= sequence_->time()) {
            ++index;
        }
        value = jsonAt(keys, json_place::within("", index == 0 ? 0 : index - 1)).value_or(value);
        value = withValue(value, "/time",
                          std::format("{:.9g}", std::round(sequence_->time() * 100.0) / 100.0))
                    .value_or(value);
        change(
            info,
            [list = to->list, index, value](const DocumentView&, const std::string& now) {
                return withElement(now, list, index, value);
            },
            json_place::within(to->list, index));
        return;
    }
    if (list.kind == DocType::Kind::List) {
        change(
            info,
            [to = *to, value](const DocumentView&, const std::string& now) {
                return withElement(now, to.list, to.index, value);
            },
            json_place::within(to->list, to->index));
        return;
    }
    const std::vector<std::string> names = namesIn(jsonAt(text, to->list).value_or("{}"));
    std::string name = tree_->describe(tree_->find("document-name"))->text;
    for (std::size_t number = 1; name.empty() || std::ranges::contains(names, name); ++number) {
        name = std::format("{}{}", say("entry", "条目"), number);
    }
    const std::string place = json_place::within(to->list, name);
    change(
        info,
        [place, value](const DocumentView&, const std::string& now) {
            return withValue(now, place, value);
        },
        holdsMany(list.element) || list.element->kind == DocType::Kind::Object ? place : to->list);
}

void DocumentPanel::move(bool down) {
    const std::string list(json_place::parentOf(place_));
    const std::size_t from = indexOf(place_);
    const std::size_t to = down ? from + 1 : from - 1;
    change(
        {.name = say("Move an entry", "移动条目")},
        [list, from, to](const DocumentView&, const std::string& text) {
            return withMoved(text, list, from, to);
        },
        json_place::within(list, to));
}

void DocumentPanel::remove() {
    change({.name = say("Remove", "移除")},
           [place = place_](const DocumentView&, const std::string& text) {
               return without(text, place);
           });
}

void DocumentPanel::rename(const std::string& name) {
    const SourceDocument* open = shown();
    const std::string above(json_place::parentOf(place_));
    const DocType* parent = open == nullptr ? nullptr : typeAt(open->type(), above);
    if (parent == nullptr || parent->kind != DocType::Kind::Map || place_.empty() ||
        holdsMany(typeAt(open->type(), place_)) || name.empty() ||
        name == json_place::nameOf(place_)) {
        return; // It is the name of a new one, which waits for the button.
    }
    change(
        {.name = say("Rename", "重命名")},
        [place = place_, name](const DocumentView&, const std::string& text) {
            return withName(text, place, name);
        },
        json_place::within(above, name));
}

void DocumentPanel::act(DocumentAction::Kind kind) {
    if (shown() != nullptr) {
        actions_.emplace_back(DocumentAction{.kind = kind});
    }
}

bool DocumentPanel::press(std::string_view id) {
    if (id == "document-listen") {
        actions_.emplace_back(Listen{.play = !listening_});
        return true;
    }
    if (id.starts_with(kLocale)) {
        locale_ = id.substr(kLocale.size());
        // Its strings are no longer what is selected, or they would choose.
        if (place_.starts_with(kLocales)) {
            place_.clear();
        }
        showParts();
        changed_ = true;
        return true;
    }
    using Kind = DocumentAction::Kind;
    constexpr std::array<std::pair<std::string_view, Kind>, 3> kActions{
        {{"document-undo", Kind::Undo},
         {"document-redo", Kind::Redo},
         {"document-close", Kind::Close}}};
    for (const auto& [name, kind] : kActions) {
        if (id == name) {
            act(kind);
            return true;
        }
    }
    if (id == "document-save") {
        actions_.emplace_back(Save{.document = true});
    } else if (id == "document-add") {
        add();
    } else if (id == "document-up" || id == "document-down") {
        move(id == "document-down");
    } else if (id == "document-remove") {
        remove();
    } else if (id == "document-tabs") {
        if (tabs_) {
            tabs_->openBelow(tree_->find(id));
        }
    } else {
        return false;
    }
    return true;
}

std::optional<std::vector<widgets::MenuItem>> DocumentPanel::takeQuestion() {
    const SourceDocument* open = shown();
    if (!std::exchange(question_, false) || open == nullptr) {
        return std::nullopt;
    }
    return viewOf(*open, open->document().text()).choices(asking_);
}

void DocumentPanel::choose(std::string_view choice) {
    const SourceDocument* open = shown();
    if (open == nullptr) {
        return;
    }
    change({.name = viewOf(*open, open->document().text()).labelOf(asking_)},
           [place = asking_, choice = std::string(choice)](const DocumentView& view,
                                                           const std::string&) {
               return view.chosen(place, choice);
           });
}

void DocumentPanel::showPreview(const std::string& image) {
    const auto node = tree_->find("document-picture");
    tree_->setImage(node, image);
    tree_->setShown(node, !image.empty());
    changed_ = true;
}

bool DocumentPanel::handle(const ui::UiEvent& event) {
    if (const auto tab = tabs_ ? tabs_->handle(event) : std::nullopt) {
        constexpr std::string_view kPrefix = "document-tab-";
        actions_.emplace_back(DocumentAction{
            .kind = DocumentAction::Kind::Show,
            .index = app::parseNumber<std::size_t>(std::string_view(*tab).substr(kPrefix.size()))
                         .value_or(0)});
        return true;
    }
    if (const auto change = parts_->handle(event)) {
        const auto row = std::ranges::find(rows_, parts_->current(), [](const DocumentRow& each) {
            return std::optional(keyOf(each.place));
        });
        if (row != rows_.end() && row->place != place_) {
            select(row->place);
        }
        return true;
    }
    if (const auto done = sequence_->handle(event)) {
        handleSequence(*done);
        return true;
    }
    if (const auto done = graph_->handle(event)) {
        if (done->place.empty()) {
            connect(done->from, done->to);
        } else {
            select(done->place);
        }
        return true;
    }
    if (event.id == "document-name") {
        const bool left = event.kind == UiEventKind::FocusChanged && !std::get<bool>(event.value);
        if (left || event.kind == UiEventKind::Submit) {
            rename(tree_->describe(tree_->find("document-name"))->text);
        }
        return true;
    }
    if (const auto edit = grid_->handle(event)) {
        const SourceDocument* open = shown();
        if (edit->value && std::holds_alternative<widgets::Reference>(*edit->value)) {
            asking_ = edit->id;
            question_ = true;
            return true;
        }
        const std::string label = viewOf(*open, open->document().text()).labelOf(edit->id);
        change({.name = label, .group = widgets::isStep(event, *edit) ? drag_ : 0},
               [edit = *edit](const DocumentView& view, const std::string&) {
                   return view.edited(edit);
               });
        return true;
    }
    drag_ += widgets::endsSteps(event) ? 1U : 0U;
    return event.kind == UiEventKind::Activate && press(event.id);
}

bool DocumentPanel::update() {
    const bool parts = parts_->update();
    const bool sequence = shows("sequence") && sequence_->update();
    const bool graph = shows("animgraph") && graph_->update();
    return std::exchange(changed_, false) || parts || sequence || graph;
}

} // namespace kagami::editor
