// SPDX-License-Identifier: Apache-2.0
#include "contacts.hpp"

#include "world_impl.hpp"

#include <kagami/core/assert.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <tuple>
#include <utility>

namespace kagami::physics {
namespace {

/// Surfaces this close touch. It absorbs the noise of a resting contact.
constexpr float kTouchDistance = 1e-3F;

[[nodiscard]] auto pairOf(const ContactEvent& event) {
    return std::pair(event.a, event.b);
}

/// Whether both bodies of `event` still exist and sleep (or are static).
[[nodiscard]] bool inactive(const JPH::PhysicsSystem& system, const ContactEvent& event) {
    const auto rests = [&system](BodyId id) {
        const JPH::Body* body =
            system.GetBodyLockInterfaceNoLock().TryGetBody(JPH::BodyID(id.value, id.generation));
        return body != nullptr && !body->IsActive();
    };
    return rests(event.bodyA) && rests(event.bodyB);
}

/// Whether the surfaces of `manifold` meet: they are within kTouchDistance, or come that close in
/// `seconds` at the present velocities. Jolt stops an approaching body at the surface within the
/// step, so its impact is only visible here, before the solver runs.
[[nodiscard]] bool touches(const JPH::Body& body1, const JPH::Body& body2,
                           const JPH::ContactManifold& manifold, float seconds) {
    if (manifold.mPenetrationDepth >= -kTouchDistance) {
        return true;
    }
    const JPH::Vec3 normal = manifold.mWorldSpaceNormal;
    for (JPH::uint i = 0; i < manifold.mRelativeContactPointsOn1.size(); ++i) {
        const float gap =
            (manifold.mRelativeContactPointsOn2[i] - manifold.mRelativeContactPointsOn1[i])
                .Dot(normal);
        const float closing = (body1.GetPointVelocity(manifold.GetWorldSpaceContactPointOn1(i)) -
                               body2.GetPointVelocity(manifold.GetWorldSpaceContactPointOn2(i)))
                                  .Dot(normal);
        if (gap - (closing * seconds) <= kTouchDistance) {
            return true;
        }
    }
    return false;
}

/// The center of the contact area, halfway between the surfaces.
[[nodiscard]] Vec3d centerOf(const JPH::ContactManifold& manifold) {
    JPH::Vec3 sum = JPH::Vec3::sZero();
    const JPH::uint count = manifold.mRelativeContactPointsOn1.size();
    for (JPH::uint i = 0; i < count; ++i) {
        sum += manifold.mRelativeContactPointsOn1[i] + manifold.mRelativeContactPointsOn2[i];
    }
    return fromJolt(manifold.mBaseOffset + (sum / (2.0F * static_cast<float>(count))));
}

[[nodiscard]] float impulseOf(const JPH::Body& body1, const JPH::Body& body2,
                              const JPH::ContactManifold& manifold,
                              const JPH::ContactSettings& settings) {
    JPH::CollisionEstimationResult result;
    JPH::EstimateCollisionResponse(body1, body2, manifold, result, settings);
    float sum = 0.0F;
    for (const float impulse : result.mContactImpulse) {
        sum += impulse;
    }
    return sum;
}

/// The impulse that stops a character moving at `velocity` against `other`, both free to move.
[[nodiscard]] float impulseOf(const JPH::CharacterVirtual& character, const JPH::Body& other,
                              const JPH::CharacterContact& contact, JPH::Vec3Arg velocity) {
    const JPH::Vec3 normal = contact.mContactNormal; // Towards the character.
    float inverseMass = 1.0F / character.GetMass();
    if (other.IsDynamic()) {
        const JPH::Vec3 lever =
            JPH::Vec3(contact.mPosition - other.GetCenterOfMassPosition()).Cross(normal);
        inverseMass += other.GetMotionProperties()->GetInverseMass() +
                       other.GetInverseInertia().Multiply3x3(lever).Dot(lever);
    }
    return std::max(0.0F, (contact.mLinearVelocity - velocity).Dot(normal)) / inverseMass;
}

} // namespace

void Contacts::setBody(std::uint32_t slot, const ContactBody& body) {
    if (bodies_.size() <= slot) {
        bodies_.resize(std::size_t{slot} + 1);
    }
    bodies_[slot] = body;
}

bool Contacts::touched(std::uint64_t a, std::uint64_t b) const {
    const auto it = std::ranges::lower_bound(events_, std::pair(a, b), {}, pairOf);
    return it != events_.end() && pairOf(*it) == std::pair(a, b) && it->phase != ContactPhase::Exit;
}

void Contacts::forbid(std::uint32_t slotA, std::uint32_t slotB) {
    const std::pair<std::uint32_t, std::uint32_t> pair = std::minmax(slotA, slotB);
    forbidden_.insert(std::ranges::upper_bound(forbidden_, pair), pair);
}

void Contacts::allow(std::uint32_t slotA, std::uint32_t slotB) {
    const std::pair<std::uint32_t, std::uint32_t> pair = std::minmax(slotA, slotB);
    const auto it = std::ranges::lower_bound(forbidden_, pair);
    KAGAMI_ASSERT(it != forbidden_.end() && *it == pair, "the pair was not forbidden");
    forbidden_.erase(it);
}

JPH::ValidateResult Contacts::OnContactValidate(const JPH::Body& body1, const JPH::Body& body2,
                                                JPH::RVec3Arg /*baseOffset*/,
                                                const JPH::CollideShapeResult& /*result*/) {
    const std::pair<std::uint32_t, std::uint32_t> pair =
        std::minmax(body1.GetID().GetIndex(), body2.GetID().GetIndex());
    return std::ranges::binary_search(forbidden_, pair)
               ? JPH::ValidateResult::RejectAllContactsForThisBodyPair
               : JPH::ValidateResult::AcceptAllContactsForThisBodyPair;
}

Guid Contacts::materialAt(const JPH::Body& body, const JPH::SubShapeID& subShape) const {
    const std::optional<Surface> surface = slotSurface(body, subShape);
    return surface ? surface->material : bodies_[body.GetID().GetIndex()].material;
}

bool Contacts::reports(const JPH::Body& body1, const JPH::Body& body2) const {
    return bodies_[body1.GetID().GetIndex()].reports || bodies_[body2.GetID().GetIndex()].reports;
}

void Contacts::identify(Record& entry, const JPH::Body& body1, const JPH::SubShapeID& subShape1,
                        const JPH::Body& body2, const JPH::SubShapeID& subShape2) const {
    ContactEvent& event = entry.event;
    event.a = bodies_[body1.GetID().GetIndex()].user;
    event.b = bodies_[body2.GetID().GetIndex()].user;
    KAGAMI_ASSERT(event.a != event.b, "bodies that report contacts need distinct users");
    event.bodyA = fromJolt(body1.GetID());
    event.bodyB = fromJolt(body2.GetID());
    event.materialA = materialAt(body1, subShape1);
    event.materialB = materialAt(body2, subShape2);
    entry.subShapeA = subShape1.GetValue();
    entry.subShapeB = subShape2.GetValue();
    if (event.a > event.b) {
        std::swap(event.a, event.b);
        std::swap(event.bodyA, event.bodyB);
        std::swap(event.materialA, event.materialB);
        std::swap(entry.subShapeA, entry.subShapeB);
        event.normal = -event.normal;
    }
}

void Contacts::add(const Record& entry) {
    const std::uint32_t index = recorded_.fetch_add(1, std::memory_order_relaxed);
    if (index < records_.size()) {
        records_[index] = entry;
        return;
    }
    const std::scoped_lock lock(mutex_);
    overflow_.emplace_back(index, entry);
}

void Contacts::record(const JPH::Body& body1, const JPH::Body& body2,
                      const JPH::ContactManifold& manifold, const JPH::ContactSettings& settings) {
    const bool sensor = settings.mIsSensor;
    if (!(sensor || reports(body1, body2)) ||
        !touches(body1, body2, manifold, sensor ? 0.0F : seconds_)) {
        return;
    }
    Record entry{.event = {.sensor = sensor,
                           .point = centerOf(manifold),
                           .normal = fromJolt(manifold.mWorldSpaceNormal)},
                 .depth = manifold.mPenetrationDepth};
    identify(entry, body1, manifold.mSubShapeID1, body2, manifold.mSubShapeID2);
    if (!sensor && !touched(entry.event.a, entry.event.b)) {
        entry.event.impulse = impulseOf(body1, body2, manifold, settings);
    }
    add(entry);
}

void Contacts::recordCharacter(const JPH::PhysicsSystem& system,
                               const JPH::CharacterVirtual& character, JPH::Vec3Arg velocity) {
    const JPH::BodyLockInterface& bodies = system.GetBodyLockInterfaceNoLock();
    const JPH::Body& own = *bodies.TryGetBody(character.GetInnerBodyID());
    for (const JPH::CharacterContact& contact : character.GetActiveContacts()) {
        const JPH::Body& other = *bodies.TryGetBody(contact.mBodyB);
        // Jolt reports the sensors that the inner body is in.
        if (!contact.mHadCollision || contact.mWasDiscarded || contact.mIsSensorB ||
            !reports(own, other)) {
            continue;
        }
        Record entry{.event = {.point = fromJolt(contact.mPosition),
                               .normal = fromJolt(-contact.mContactNormal)},
                     .depth = -contact.mDistance};
        identify(entry, own, {}, other, contact.mSubShapeIDB);
        if (!touched(entry.event.a, entry.event.b)) {
            entry.event.impulse = impulseOf(character, other, contact, velocity);
        }
        add(entry);
    }
}

void Contacts::beginStep(const JPH::PhysicsSystem& system, float seconds) {
    seconds_ = seconds;
    recorded_.store(0, std::memory_order_relaxed);
    asleep_.resize(events_.size());
    std::ranges::transform(events_, asleep_.begin(), [&system](const ContactEvent& event) {
        return event.phase != ContactPhase::Exit && inactive(system, event);
    });
}

void Contacts::endStep(const JPH::PhysicsSystem& system) {
    const std::uint32_t recorded = recorded_.load(std::memory_order_relaxed);
    if (!overflow_.empty()) {
        records_.resize(recorded);
        for (const auto& [index, entry] : overflow_) {
            records_[index] = entry;
        }
        overflow_.clear();
    }
    keys_.clear();
    for (std::uint32_t i = 0; i < recorded; ++i) {
        keys_.push_back({.a = records_[i].event.a, .b = records_[i].event.b, .record = i});
    }
    const auto pairOfKey = [](const Key& key) { return std::pair(key.a, key.b); };
    std::ranges::sort(keys_, {}, pairOfKey);
    // The deepest manifold of a pair comes first. The order of the records depends on the threads
    // only between pairs.
    const auto rank = [this](const Key& key) {
        const Record& r = records_[key.record];
        return std::tuple(-r.depth, r.subShapeA, r.subShapeB, key.record);
    };
    next_.clear();
    std::size_t old = 0; // Of events_.
    // Adds the event of a pair that touched before and was not recorded in this step.
    const auto settle = [&](std::size_t index) {
        const ContactEvent& before = events_[index];
        if (before.phase == ContactPhase::Exit) {
            return;
        }
        // Jolt reports nothing for a pair at rest, so it keeps touching.
        if (asleep_[index] && inactive(system, before)) {
            next_.push_back(before);
            next_.back().phase = ContactPhase::Stay;
            next_.back().impulse = 0.0F;
            return;
        }
        next_.push_back({.a = before.a,
                         .b = before.b,
                         .bodyA = before.bodyA,
                         .bodyB = before.bodyB,
                         .phase = ContactPhase::Exit,
                         .sensor = before.sensor});
    };
    for (auto key = keys_.begin(); key != keys_.end();) {
        const auto end = std::find_if(key, keys_.end(), [&](const Key& other) {
            return pairOfKey(other) != pairOfKey(*key);
        });
        ContactEvent event = records_[std::ranges::min_element(key, end, {}, rank)->record].event;
        for (; old < events_.size() && pairOf(events_[old]) < pairOf(event); ++old) {
            settle(old);
        }
        if (old < events_.size() && pairOf(events_[old]) == pairOf(event)) {
            event.phase =
                events_[old].phase == ContactPhase::Exit ? ContactPhase::Enter : ContactPhase::Stay;
            ++old;
        }
        for (; key != end; ++key) {
            event.impulse = std::max(event.impulse, records_[key->record].event.impulse);
        }
        next_.push_back(event);
    }
    for (; old < events_.size(); ++old) {
        settle(old);
    }
    std::swap(events_, next_);
}

void Contacts::write(BinaryWriter& out) const {
    const auto writeGuid = [&out](const Guid& guid) {
        out.u64(guid.high);
        out.u64(guid.low);
    };
    const auto writeBody = [&out](BodyId id) {
        out.u32(id.value);
        out.u8(id.generation);
    };
    out.u32(static_cast<std::uint32_t>(events_.size()));
    for (const ContactEvent& event : events_) {
        out.u64(event.a);
        out.u64(event.b);
        writeBody(event.bodyA);
        writeBody(event.bodyB);
        out.u8(static_cast<std::uint8_t>(event.phase));
        out.u8(event.sensor ? 1 : 0);
        out.f64(event.point.x);
        out.f64(event.point.y);
        out.f64(event.point.z);
        out.f32(event.normal.x);
        out.f32(event.normal.y);
        out.f32(event.normal.z);
        out.f32(event.impulse);
        writeGuid(event.materialA);
        writeGuid(event.materialB);
    }
}

std::vector<ContactEvent> Contacts::read(BinaryReader& in, std::uint32_t maxBodies) {
    const auto readGuid = [&in] {
        const std::uint64_t high = in.u64();
        return Guid{.high = high, .low = in.u64()};
    };
    const auto readBody = [&in] {
        const std::uint32_t value = in.u32();
        return BodyId{.value = value, .generation = in.u8()};
    };
    std::vector<ContactEvent> events;
    const std::uint32_t count = in.u32();
    for (std::uint32_t i = 0; i < count && in.ok(); ++i) {
        ContactEvent event;
        event.a = in.u64();
        event.b = in.u64();
        event.bodyA = readBody();
        event.bodyB = readBody();
        const std::uint8_t phase = in.u8();
        event.phase = static_cast<ContactPhase>(phase);
        const std::uint8_t sensor = in.u8();
        event.sensor = sensor != 0;
        event.point.x = in.f64();
        event.point.y = in.f64();
        event.point.z = in.f64();
        event.normal.x = in.f32();
        event.normal.y = in.f32();
        event.normal.z = in.f32();
        event.impulse = in.f32();
        event.materialA = readGuid();
        event.materialB = readGuid();
        const auto numbers = {event.point.x,          event.point.y,
                              event.point.z,          double{event.normal.x},
                              double{event.normal.y}, double{event.normal.z},
                              double{event.impulse}};
        const bool finite =
            std::ranges::all_of(numbers, [](double value) { return std::isfinite(value); });
        if (event.a >= event.b || event.bodyA.value >= maxBodies ||
            event.bodyB.value >= maxBodies || sensor > 1 || !finite ||
            phase > static_cast<std::uint8_t>(ContactPhase::Exit) ||
            (!events.empty() && pairOf(events.back()) >= pairOf(event))) {
            in.fail();
            break;
        }
        events.push_back(event);
    }
    return events;
}

} // namespace kagami::physics
