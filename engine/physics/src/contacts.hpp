// SPDX-License-Identifier: Apache-2.0
#pragma once

// Contact events (docs/physics.md §4). Jolt's callbacks come from many threads and stop when a body
// falls asleep, so the touching pairs are kept here, sorted, and compared step by step.

#include "jolt.hpp"

#include <kagami/core/binary_io.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/physics/world.hpp>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace kagami::physics {

/// What contact events take from a BodyDesc.
struct ContactBody {
    std::uint64_t user = 0;
    Guid material;
    bool reports = false;
    bool character = false; ///< It is the inner body of a character.
};

class Contacts final : public JPH::ContactListener {
public:
    /// Of the live body in `slot`.
    void setBody(std::uint32_t slot, const ContactBody& body);

    [[nodiscard]] const ContactBody& bodyAt(std::uint32_t slot) const { return bodies_[slot]; }

    /// Keeps the bodies in two slots from colliding, until allow() was called as often.
    void forbid(std::uint32_t slotA, std::uint32_t slotB);
    void allow(std::uint32_t slotA, std::uint32_t slotB);

    /// The material of `body` at `subShape`, or null.
    [[nodiscard]] Guid materialAt(const JPH::Body& body, const JPH::SubShapeID& subShape) const;

    /// Call around the moves of the characters and PhysicsSystem::Update.
    void beginStep(const JPH::PhysicsSystem& system, float seconds);
    void endStep(const JPH::PhysicsSystem& system);

    /// Records what a character touched when it moved at `velocity`: Jolt reports nothing for a
    /// kinematic body against static and kinematic ones.
    void recordCharacter(const JPH::PhysicsSystem& system, const JPH::CharacterVirtual& character,
                         JPH::Vec3Arg velocity);

    /// The events of the last step, sorted by (a, b).
    [[nodiscard]] std::span<const ContactEvent> events() const noexcept { return events_; }

    void clear() noexcept { events_.clear(); }
    void write(BinaryWriter& out) const;
    /// Fails `in` unless the events are those of a write() in a world of `maxBodies`.
    [[nodiscard]] static std::vector<ContactEvent> read(BinaryReader& in, std::uint32_t maxBodies);
    void restore(std::vector<ContactEvent>&& events) noexcept { events_ = std::move(events); }

    // Called by Jolt during the step, from several threads. The callbacks of one pair are
    // serialized, in an order that does not depend on the threads.
    JPH::ValidateResult OnContactValidate(const JPH::Body& body1, const JPH::Body& body2,
                                          JPH::RVec3Arg baseOffset,
                                          const JPH::CollideShapeResult& result) override;
    void OnContactAdded(const JPH::Body& body1, const JPH::Body& body2,
                        const JPH::ContactManifold& manifold,
                        JPH::ContactSettings& settings) override {
        record(body1, body2, manifold, settings);
    }
    void OnContactPersisted(const JPH::Body& body1, const JPH::Body& body2,
                            const JPH::ContactManifold& manifold,
                            JPH::ContactSettings& settings) override {
        record(body1, body2, manifold, settings);
    }

private:
    /// One manifold of a touching pair.
    struct Record {
        ContactEvent event;
        float depth = 0.0F;
        std::uint32_t subShapeA = 0;
        std::uint32_t subShapeB = 0;
    };
    /// Of records_[record]. Sorted in place of the records, which are large.
    struct Key {
        std::uint64_t a = 0;
        std::uint64_t b = 0;
        std::uint32_t record = 0;
    };

    void record(const JPH::Body& body1, const JPH::Body& body2,
                const JPH::ContactManifold& manifold, const JPH::ContactSettings& settings);
    [[nodiscard]] bool reports(const JPH::Body& body1, const JPH::Body& body2) const;
    /// Fills in the bodies and materials of `entry`, a contact from body1 to body2, and turns it
    /// so that a < b.
    void identify(Record& entry, const JPH::Body& body1, const JPH::SubShapeID& subShape1,
                  const JPH::Body& body2, const JPH::SubShapeID& subShape2) const;
    void add(const Record& entry);
    [[nodiscard]] bool touched(std::uint64_t a, std::uint64_t b) const;

    std::vector<ContactBody> bodies_; ///< By slot.
    /// The slots, smaller first, of the pairs that joints keep from colliding: sorted, one entry
    /// per joint.
    std::vector<std::pair<std::uint32_t, std::uint32_t>> forbidden_;
    std::vector<ContactEvent> events_;
    std::vector<bool> asleep_; ///< By event: neither body was active when the step began.
    std::vector<ContactEvent> next_;
    float seconds_ = 0.0F;
    /// How many contacts this step recorded. They are the first ones of records_, which only grows;
    /// those that did not fit wait in overflow_, with their index, for the end of the step.
    std::atomic<std::uint32_t> recorded_ = 0;
    std::vector<Record> records_;
    std::mutex mutex_; ///< Guards overflow_ during the step.
    std::vector<std::pair<std::uint32_t, Record>> overflow_;
    std::vector<Key> keys_; ///< Scratch of endStep().
};

} // namespace kagami::physics
