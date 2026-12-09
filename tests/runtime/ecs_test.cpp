// SPDX-License-Identifier: Apache-2.0
// Archetype ECS (docs/data_model.md §2): entity lifetime, archetype moves, chunked iteration,
// byte-identical snapshot/rollback, and deterministic parallel system scheduling.

#include <kagami/core/hash.hpp>
#include <kagami/core/jobs.hpp>
#include <kagami/runtime/ecs.hpp>
#include <kagami/runtime/schedule.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <memory>
#include <ranges>
#include <utility>
#include <vector>

namespace runtime = kagami::runtime;
using runtime::Entity;
using runtime::Light;
using runtime::Registry;
using runtime::Spin;
using runtime::Transform;

namespace {

Transform at(double x) {
    return Transform{.position = {x, 0.0, 0.0}};
}

/// A registry spread over several chunks and archetypes.
Registry populated(std::uint32_t count) {
    Registry registry;
    for (std::uint32_t i = 0; i < count; ++i) {
        const Entity e = registry.create(runtime::componentMask<Transform>());
        registry.set(e, at(i));
        if (i % 3 == 0) {
            registry.set(e, Spin{.radiansPerSecond = static_cast<float>(i)});
        }
    }
    return registry;
}

std::vector<std::byte> canonical(const Registry& registry) {
    kagami::BinaryWriter out;
    registry.writeCanonical(out);
    return out.take();
}

} // namespace

TEST_CASE("entities are generational: indices are reused LIFO and stale handles are rejected") {
    Registry registry;
    const Entity a = registry.create();
    const Entity b = registry.create();
    CHECK(a.index() == 0);
    CHECK(b.index() == 1);
    CHECK(registry.size() == 2);
    CHECK(registry.destroy(a));
    CHECK_FALSE(registry.destroy(a));
    CHECK_FALSE(registry.alive(a));
    const Entity c = registry.create();
    CHECK(c.index() == a.index());
    CHECK(c.generation() == a.generation() + 1);
    CHECK(registry.get<Transform>(a) == nullptr);
    CHECK(registry.entityAt(c.index()) == c);
    CHECK_FALSE(registry.entityAt(7).isValid());
    CHECK(runtime::entityFromPacked(c.packed()) == c);
}

TEST_CASE("adding and removing components moves rows between archetypes and keeps data") {
    Registry registry = populated(2000);
    std::vector<runtime::Entity> all;
    std::ranges::copy(registry.entities(), std::back_inserter(all));
    REQUIRE(all.size() == 2000);
    // Default-construction applies schema defaults.
    const Entity lit = all[10];
    const Light& light = registry.set(lit, Light{.intensity = 5.0F});
    CHECK(light.outerCone == doctest::Approx(kagami::kPi));
    CHECK(registry.mask(lit) == runtime::componentMask<Transform, Light>());
    CHECK(registry.get<Transform>(lit)->position.x == 10.0);
    CHECK(registry.remove<Transform>(lit));
    CHECK_FALSE(registry.remove<Transform>(lit));
    CHECK(registry.get<Light>(lit)->intensity == 5.0F);

    // Destroying many rows swap-removes across chunks; every survivor keeps its own data.
    for (std::uint32_t i = 0; i < 2000; i += 2) {
        registry.destroy(all[i]);
    }
    CHECK(registry.size() == 1000);
    std::uint32_t checked = 0;
    registry.each<const Transform>([&](Entity e, const Transform& t) {
        CHECK(t.position.x == static_cast<double>(e.index()));
        ++checked;
    });
    CHECK(checked == 1000);
    std::uint32_t spinning = 0;
    registry.each<Transform, const Spin>([&](Entity e, Transform&, const Spin& s) {
        CHECK(s.radiansPerSecond == static_cast<float>(e.index()));
        ++spinning;
    });
    CHECK(spinning == 333); // odd indices divisible by 3
}

TEST_CASE("chunk ranges split anywhere concatenate to the full iteration order") {
    const Registry registry = populated(3000); // Two archetypes, several chunks each.
    const runtime::ComponentMask required = runtime::componentMask<Transform>();
    const std::uint32_t count = registry.chunkCount(required);
    REQUIRE(count > 2);
    const auto visit = [&](std::uint32_t begin, std::uint32_t end) {
        std::vector<std::pair<std::uint32_t, std::uint32_t>> out;
        registry.forChunks(required, begin, end, [&](runtime::ChunkRef ref) {
            out.emplace_back(ref.archetype, ref.chunk);
        });
        return out;
    };
    const auto all = visit(0, count);
    CHECK(all.size() == count);
    for (std::uint32_t split = 0; split <= count; ++split) {
        auto joined = visit(0, split);
        const auto tail = visit(split, count);
        joined.insert(joined.end(), tail.begin(), tail.end());
        CHECK(joined == all);
    }
    CHECK(registry.chunkCount(runtime::componentMask<Transform, Spin>()) < count);
}

TEST_CASE("snapshot -> mutate -> rollback restores a byte-identical state") {
    Registry registry = populated(1500);
    registry.resource<runtime::Environment>().radiance = {0.5F, 0.25F, 1.0F};
    const Registry snapshot = registry;
    const std::uint64_t before = registry.stateHash();
    const std::vector<std::byte> bytes = canonical(registry);

    // Structural and value mutations of every kind.
    std::vector<runtime::Entity> all;
    std::ranges::copy(registry.entities(), std::back_inserter(all));
    registry.destroy(all[3]);
    registry.destroy(all[700]);
    const Entity spawned = registry.create(runtime::componentMask<Transform, Light>());
    registry.set(spawned, at(-1.0));
    registry.set(all[5], Light{.kind = runtime::LightKind::Spot});
    registry.remove<Spin>(all[6]);
    registry.get<Transform>(all[9])->scale = {2.0F, 2.0F, 2.0F};
    registry.resource<runtime::Camera>().ev100 = 3.0F;
    CHECK(registry.stateHash() != before);

    registry = snapshot;
    CHECK(registry.stateHash() == before);
    CHECK(canonical(registry) == bytes);
    // The restored free list and generations behave like the original.
    Registry original = snapshot;
    CHECK(registry.create() == original.create());
}

TEST_CASE("canonical records read each live slot's current row") {
    // writeCanonical() resolves components from a slot's own (archetype, chunk, row) instead of
    // calling mask()/component(). Those two must agree for every row, so this compares the record
    // section against a writer that goes back through the accessors. The cases below are the only
    // ways a slot's location changes: creation, swap-removal (the last row fills the hole and its
    // slot is patched), slot reuse with a bumped generation, and a move between archetypes.
    // The accessor-only writer for the record section. Everything before it (slot table, free
    // list, resources) is covered by the existing round-trip tests, so only records are compared.
    const auto recordsViaAccessors = [](const Registry& registry) {
        kagami::BinaryWriter out;
        for (const Entity entity : registry.entities()) {
            const runtime::ComponentMask mask = registry.mask(entity);
            out.u64(entity.packed());
            out.u64(mask);
            for (std::uint32_t id = 0; id < runtime::kComponentCount; ++id) {
                if (((mask >> id) & 1U) != 0) {
                    runtime::kComponents[id].write(out, registry.component(entity, id));
                }
            }
        }
        return out.take();
    };
    // The same records, cut out of a full canonical stream. The resource section sits before them
    // and its length depends on the schema, so its end is found by writing the resources alone.
    const auto resourceBytes = [](const Registry& registry) {
        kagami::BinaryWriter out;
        for (std::uint32_t id = 0; id < runtime::kResourceCount; ++id) {
            runtime::kResources[id].write(out, registry.resource(id));
        }
        return out.take();
    };
    const auto recordsOf = [](const std::vector<std::byte>& stream,
                              std::size_t resources) -> std::vector<std::byte> {
        kagami::BinaryReader in(stream);
        const std::uint32_t slots = in.u32();
        for (std::uint32_t i = 0; i < slots; ++i) {
            static_cast<void>(in.u32());
            static_cast<void>(in.u8());
        }
        const std::uint32_t freeCount = in.u32();
        for (std::uint32_t i = 0; i < freeCount; ++i) {
            static_cast<void>(in.u32());
        }
        const std::size_t header = stream.size() - in.remaining();
        const std::span<const std::byte> bytes(stream);
        return {bytes.begin() + static_cast<std::ptrdiff_t>(header + resources), bytes.end()};
    };

    Registry registry = populated(40);
    const auto agrees = [&] {
        const std::vector<std::byte> full = canonical(registry);
        const std::vector<std::byte> slow = recordsViaAccessors(registry);
        const std::vector<std::byte> fast = recordsOf(full, resourceBytes(registry).size());
        REQUIRE(fast.size() == slow.size());
        return std::ranges::equal(fast, slow);
    };
    CHECK(agrees());

    // Creation, in a new archetype.
    const Entity spawned = registry.create(runtime::componentMask<Transform, Light>());
    registry.set(spawned, at(123.0));
    CHECK(agrees());

    // Swap-removal: the last row of the last chunk fills the hole, so the slot that moves has to
    // serialize from its new row.
    std::vector<Entity> all;
    std::ranges::copy(registry.entities(), std::back_inserter(all));
    REQUIRE(all.size() > 4);
    REQUIRE(registry.destroy(all.front()));
    CHECK(agrees());
    REQUIRE(registry.destroy(all.back()));
    CHECK(agrees());

    // Slot reuse with a bumped generation.
    const Entity reusedEntity = registry.create(runtime::componentMask<Transform>());
    registry.set(reusedEntity, at(-7.5));
    CHECK(agrees());

    // A move between archetypes keeps the shared columns and adds Light.
    registry.set(all.at(1), Light{.kind = runtime::LightKind::Spot});
    CHECK(agrees());
    CHECK(registry.get<Light>(all.at(1))->kind == runtime::LightKind::Spot);
    CHECK(registry.get<Transform>(all.at(1))->position.x == 1.0);

    // The state round-trips through readCanonical byte-identically. The reader borrows the bytes,
    // so they outlive it here.
    const std::vector<std::byte> stream = canonical(registry);
    kagami::BinaryReader in(stream);
    const auto decoded = Registry::readCanonical(in);
    REQUIRE(decoded.has_value());
    CHECK(canonical(*decoded) == stream);
    CHECK(decoded->stateHash() == kagami::hash64(stream));
}

TEST_CASE("systems are batched by declared access and run deterministically in parallel") {
    runtime::Schedule schedule;
    const auto system = [](const char* name, runtime::SystemAccess access, auto run) {
        return runtime::SystemDesc{.name = name, .access = access, .run = run};
    };
    // history and spin both touch Transform: spin must follow history.
    schedule.add(system("history",
                        {.readComponents = runtime::componentMask<Transform>(),
                         .writeComponents = runtime::componentMask<runtime::PreviousTransform>()},
                        [](runtime::SystemContext& context) {
                            context.eachParallel<const Transform, runtime::PreviousTransform>(
                                [](Entity, const Transform& t, runtime::PreviousTransform& p) {
                                    p.value = t;
                                });
                        }));
    schedule.add(system(
        "spin",
        {.readComponents = runtime::componentMask<Spin>(),
         .writeComponents = runtime::componentMask<Transform>()},
        [](runtime::SystemContext& context) {
            const float dt = context.tickSeconds();
            context.eachParallel<Transform, const Spin>([dt](Entity, Transform& t, const Spin& s) {
                t.rotation = kagami::normalize(
                    kagami::quatFromAxisAngle(s.axis, s.radiansPerSecond * dt) * t.rotation);
            });
        }));
    // Independent of both: shares their batch.
    schedule.add(system("exposure", {.writeResources = 1U << runtime::kResourceId<runtime::Camera>},
                        [](runtime::SystemContext& context) {
                            context.resource<runtime::Camera>().ev100 += 0.5F;
                        }));
    // Structural changes are deferred and applied in registration order.
    schedule.add(system("spawner", {}, [](runtime::SystemContext& context) {
        context.commands().push(
            [](Registry& r) { (void)r.create(runtime::componentMask<Spin>()); });
    }));
    REQUIRE(schedule.batches().size() == 2);
    CHECK(schedule.batches()[0] == std::vector<std::uint32_t>{0, 2, 3});
    CHECK(schedule.batches()[1] == std::vector<std::uint32_t>{1});

    const auto simulate = [&](kagami::JobSystem* jobs) {
        Registry registry = populated(3000);
        for (const Entity e : registry.entities()) {
            registry.set(e, runtime::PreviousTransform{});
        }
        for (int tick = 0; tick < 30; ++tick) {
            schedule.run(registry, jobs, 1.0F / 60.0F);
        }
        CHECK(registry.size() == 3030);
        CHECK(registry.resource<runtime::Camera>().ev100 == 15.0F);
        return registry.stateHash();
    };
    auto jobs = kagami::JobSystem::create({.workerCount = 4});
    REQUIRE(jobs.has_value());
    const std::uint64_t serial = simulate(nullptr);
    for (int run = 0; run < 3; ++run) {
        CHECK(simulate(jobs->get()) == serial);
    }
}
