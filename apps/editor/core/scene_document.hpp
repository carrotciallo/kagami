// SPDX-License-Identifier: Apache-2.0
#pragma once

// An open scene (RFC 0006 §3.3): its source text with a history of edits, and the edit world that
// follows it. The text is the truth. An edit rewrites the fields that it changes, and undo puts the
// former text back, so a scene without edits keeps every byte.

#include "json_text.hpp"

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/runtime/scene_io.hpp>
#include <kagami/runtime/world.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::editor {

struct EditInfo {
    std::string name; ///< For the history.
    /// Edits in a row with the same group, as those of one drag, are undone together. 0: alone.
    std::uint64_t group = 0;
};

/// A change of the source of a prefab, which is a part of an edit of the scene.
struct SourceEdit {
    Guid prefab;
    std::filesystem::path file; ///< What the resolver reads for `prefab`.
    std::string before;
    std::string after;
};

class SceneDocument {
public:
    /// Reads a source scene of any schema version. The first edit of an older one brings its text
    /// up to date. `prefabs` finds the scenes of its prefab instances; without it, they make no
    /// entities.
    [[nodiscard]] static Result<SceneDocument> open(std::string text,
                                                    runtime::PrefabResolver prefabs = {});

    /// The scene for World::create(). The other functions take the world made of it.
    [[nodiscard]] const runtime::Registry& scene() const { return scene_; }

    /// Changes the world and, in the same way, the text. A component that is new to an entity
    /// states the fields that differ from their defaults; else only those that differ from the
    /// world are written. What names a removed entity names none then. Fails, and changes nothing,
    /// when the world refuses it.
    [[nodiscard]] Result<void> apply(runtime::World& world, const EditInfo& info,
                                     const runtime::EditScene& edit);
    /// Makes an edit that the world has taken already, as one of an agent: `before` is the world
    /// without it. Fails, and changes nothing, when the scene file cannot hold it.
    [[nodiscard]] Result<void> adopt(const runtime::Registry& before,
                                     const runtime::Registry& after, const EditInfo& info);
    /// Changes the groups and prefab instances to those of `text`, a result of prefab_edits.hpp for
    /// text(). The world gets the entities of the instances.
    [[nodiscard]] Result<void> applyText(runtime::World& world, const EditInfo& info,
                                         std::string_view text);
    /// The same, along with the source of a prefab. The file changes once the world has taken the
    /// new source for every instance; if it cannot be written, nothing changes. undo() puts the
    /// file back, unless something else has changed it since.
    [[nodiscard]] Result<void> applyWithSource(runtime::World& world, const EditInfo& info,
                                               std::string_view text, SourceEdit source);
    /// Another program or document has changed a prefab: makes the instances anew.
    [[nodiscard]] Result<void> refreshPrefabs(runtime::World& world);
    /// Takes the last edit back, or makes it again; there is one.
    [[nodiscard]] Result<void> undo(runtime::World& world);
    [[nodiscard]] Result<void> redo(runtime::World& world);
    [[nodiscard]] bool canUndo() const { return done_ != 0; }
    [[nodiscard]] bool canRedo() const { return done_ != history_.size(); }
    /// Of the edit that undo() or redo() would take.
    [[nodiscard]] std::string_view undoName() const { return history_[done_ - 1].info.name; }
    /// EditInfo::group of the last edit; 0 without one.
    [[nodiscard]] std::uint64_t undoGroup() const {
        return done_ != 0 ? history_[done_ - 1].info.group : 0;
    }
    [[nodiscard]] std::string_view redoName() const { return history_[done_].info.name; }

    /// What the file should hold now.
    [[nodiscard]] std::string text() const;
    /// Whether text() is another one than at the last save.
    [[nodiscard]] bool modified() const { return saved_ != done_; }
    void setSaved();
    /// The file does not hold this text, as after a recovery.
    void setUnsaved() { saved_.reset(); }

    /// The entities of the world by the ids of the file, without those of prefab instances.
    [[nodiscard]] const runtime::SceneIds& ids() const { return ids_; }
    /// The groups and prefab instances of the text.
    [[nodiscard]] const runtime::SceneSourceMetadata& metadata() const { return metadata_; }

    /// Where an entity of a prefab instance comes from.
    struct Member {
        std::uint64_t instance = 0;
        std::uint64_t id = 0; ///< In the prefab; 0 for one of a prefab within it.
    };
    /// None for an entity of the scene itself.
    [[nodiscard]] std::optional<Member> memberOf(runtime::Entity entity) const;
    /// Of a prefab instance; empty for an id that there is none with.
    [[nodiscard]] std::span<const runtime::Entity> entitiesOf(std::uint64_t instance) const;

private:
    /// A piece of the text and where it stands among its siblings.
    struct Placed {
        std::size_t index = 0;
        JsonItem item;
    };
    /// Of an entity or, with the id 0, of the outermost member `key`. None: not there.
    struct Change {
        std::uint64_t id = 0;
        std::string key;
        std::optional<Placed> before;
        std::optional<Placed> after;
    };
    struct Edit {
        EditInfo info;
        std::vector<Change> changes; ///< In the order in which they were made.
        std::optional<SourceEdit> source;
    };

    /// The world has the entities of an instance.
    struct Instance {
        std::string body; ///< What of its text makes them.
        std::vector<runtime::Entity> entities;
        std::vector<runtime::MemberPath> paths; ///< Of each of `entities`.
        runtime::SceneIds members;
    };
    using Instances = std::map<std::uint64_t, Instance>;
    /// An edit, taken apart into the text and what follows from it.
    struct Plan {
        std::vector<Change> changes;
        std::uint64_t nextId = 0;
    };

    SceneDocument(std::string original, std::string_view current, runtime::Registry scene,
                  runtime::PrefabResolver prefabs);

    /// `made` are the entities of `edit.created`, and `world` is the one before the edit.
    [[nodiscard]] Result<Plan> plan(const runtime::Registry& world, runtime::EditScene edit,
                                    std::span<const runtime::Entity> made) const;
    /// text() after the part of an edit that concerns prefab instances and groups, which leaves
    /// `edit`.
    [[nodiscard]] Result<std::string> planInstances(const runtime::Registry& world,
                                                    runtime::EditScene& edit) const;
    /// The members `groups` and `prefabs` of `text` that differ from those here.
    [[nodiscard]] std::vector<Change> metadataChanges(std::string_view text) const;
    /// The entities that `body` makes, in place of those of `old` if any, with what they take in
    /// `edit`.
    [[nodiscard]] Result<Instance> expand(const runtime::Registry& world, const Instance* old,
                                          std::string body, runtime::EditScene& edit) const;
    /// The same for all of the array `prefabs`.
    [[nodiscard]] Result<Instances> expandAll(const runtime::Registry& world,
                                              std::string_view prefabs,
                                              runtime::EditScene& edit) const;
    /// The array `prefabs` once these changes are made, or taken back.
    [[nodiscard]] std::string prefabsAfter(std::span<const Change> changes, bool back) const;
    /// The bodies of the instances that the world shows as the text has them.
    void readBodies();
    void readMetadata();

    [[nodiscard]] std::size_t indexOf(std::uint64_t id) const;
    /// The text of the entity `id` with the components of `edits`, which concern it.
    [[nodiscard]] Change changed(const runtime::Registry& world, std::uint64_t id,
                                 std::span<const runtime::ComponentEdit> edits,
                                 const runtime::SceneIds& ids) const;
    [[nodiscard]] Change created(std::uint64_t id, std::size_t index,
                                 std::span<const runtime::ComponentEdit> edits,
                                 const runtime::SceneIds& ids) const;
    [[nodiscard]] Change changedResources(const runtime::Registry& world,
                                          std::span<const runtime::ResourceEdit> edits) const;
    /// Puts one side of a change into the text in place of the other.
    void replace(const Change& change, const std::optional<Placed>& from,
                 const std::optional<Placed>& to);
    void take(std::span<const Change> changes);
    void takeBack(std::span<const Change> changes);
    /// Brings the world from one state of the changed pieces to the other.
    [[nodiscard]] Result<void> follow(runtime::World& world, std::span<const Change> changes,
                                      bool back);
    /// The same, and reads the prefab of every instance again.
    [[nodiscard]] Result<void> followAnew(runtime::World& world, std::span<const Change> changes,
                                          bool back);
    /// The same with the source of a prefab, whose file it writes.
    [[nodiscard]] Result<void> followSource(runtime::World& world, std::span<const Change> changes,
                                            const SourceEdit& source, bool back);
    [[nodiscard]] bool sourceIs(const SourceEdit& source, std::string_view text) const;
    void remember(const EditInfo& info, std::vector<Change> changes);

    std::string original_; ///< As opened: the text without any edit.
    std::string head_;     ///< Before and after the outermost object.
    std::string tail_;
    JsonList root_;                    ///< Without the text of the entities.
    JsonList entities_;                ///< In the order of the file.
    std::vector<std::uint64_t> order_; ///< The ids of entities_.
    runtime::PrefabResolver prefabs_;
    runtime::Registry scene_;
    runtime::SceneIds ids_;
    Instances instances_;
    runtime::SceneSourceMetadata metadata_;
    std::uint64_t nextId_ = 1; ///< Never one that this scene has had.
    std::vector<Edit> history_;
    std::size_t done_ = 0;                 ///< The edits of history_ that are in the text.
    std::optional<std::size_t> saved_ = 0; ///< done_ at the last save; none if that state is gone.
};

} // namespace kagami::editor
