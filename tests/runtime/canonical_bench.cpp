// SPDX-License-Identifier: Apache-2.0
// Canonical-serialization and transaction benchmark (docs/data_model.md §2, §6). Builds a
// registry of `entities` rows, optionally with `bodies` rigid bodies, then reports the cost of
// writeCanonical(), stateHash(), World::snapshot() and begin()/rollback() over `samples` timed
// iterations after `warmup` untimed ones. Each measurement is one line so a caller can aggregate
// medians across repeated processes; peak RSS is reported once at the end.
//
// Usage: kagami_canonical_bench <entities> <bodies> [warmup] [samples]
//        kagami_canonical_bench --bytes <entities> <bodies>
//
// `--bytes` prints the size and hash of the canonical registry stream and the world state hash,
// so two builds of the same source can be shown to serialise identically.
//
// This is a measurement tool, not a gate: no wall-clock threshold is checked.

#include <kagami/core/binary_io.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/world.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace runtime = kagami::runtime;
using runtime::Registry;
using runtime::World;

namespace {

/// Longest name a `Name` component holds (it stores 64 bytes, NUL padded).
constexpr std::size_t kMaxNameBytes = 63;

[[noreturn]] void die(std::string_view message) {
    std::println(stderr, "canonical_bench: {}", message);
    std::exit(1); // NOLINT(concurrency-mt-unsafe): single-threaded at this point.
}

World mustWorld(kagami::Result<World> result, std::string_view what) {
    if (!result) {
        die(std::format("{}: {}", what, result.error().message));
    }
    return std::move(*result);
}

/// Reports the failure of a `Result<void>` and returns nothing.
void must(kagami::Result<void> result, std::string_view what) {
    if (!result) {
        die(std::format("{}: {}", what, result.error().message));
    }
}

/// Resident set size in bytes from /proc/self/status, or 0 when unavailable.
std::uint64_t peakRssBytes() {
    std::ifstream status("/proc/self/status");
    if (!status) {
        return 0;
    }
    std::string line;
    while (std::getline(status, line)) {
        if (!line.starts_with("VmHWM:")) {
            continue;
        }
        const std::size_t colon = line.find(':');
        const std::size_t first = line.find_first_of("0123456789", colon);
        if (first == std::string::npos) {
            return 0;
        }
        std::uint64_t kilobytes = 0;
        const std::string_view digits = std::string_view(line).substr(first);
        // MSVC lacks the from_chars overload taking string_view iterators, so use the pointer
        // range. `digits` is a subrange of `line` and keeps it alive; the end is one past it.
        const char* const begin = digits.data();
        const char* const end =
            begin + digits.size(); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
        const auto parsed = std::from_chars(begin, end, kilobytes);
        return parsed.ec == std::errc{} ? kilobytes * 1024 : 0;
    }
    return 0;
}

/// A registry of `entities` named, transformed rows; the first `bodies` also carry a RigidBody.
Registry buildRegistry(std::uint32_t entities, std::uint32_t bodies) {
    Registry registry;
    for (std::uint32_t i = 0; i < entities; ++i) {
        // A previous transform is part of every scene row (World::create requires it), and
        // including it here keeps the benchmark's archetypes identical to a spawned scene's.
        const runtime::Entity entity =
            registry.create(runtime::componentMask<runtime::Name, runtime::Transform,
                                                   runtime::PreviousTransform>());
        const std::string name = std::format("entity_{}", i);
        auto* const stored = registry.get<runtime::Name>(entity);
        if (stored == nullptr) {
            die(std::format("registry returned no Name storage for entity {}", i));
        }
        std::memcpy(stored->value.data(), name.data(), std::min(name.size(), kMaxNameBytes));
        const runtime::Transform transform{
            .position = kagami::Vec3d{static_cast<double>(i) * 1.5, 0.0, 0.0},
            .rotation = kagami::Quat{0.0F, 0.0F, 0.0F, 1.0F},
            .scale = kagami::Vec3{1.0F, 1.0F, 1.0F},
        };
        *registry.get<runtime::Transform>(entity) = transform;
        *registry.get<runtime::PreviousTransform>(entity) =
            runtime::PreviousTransform{.value = transform};
        if (i < bodies) {
            registry.set(entity, runtime::RigidBody{.motion = runtime::MotionType::Dynamic,
                                                    .shape = runtime::ShapeKind::Box,
                                                    .halfExtents = kagami::Vec3{0.5F, 0.5F, 0.5F},
                                                    .radius = 0.5F,
                                                    .halfHeight = 0.5F,
                                                    .friction = 0.5F,
                                                    .restitution = 0.0F,
                                                    .density = 1000.0F});
        }
    }
    return registry;
}

double median(std::vector<double> values) {
    if (values.empty()) {
        return 0.0;
    }
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::ranges::nth_element(values, middle);
    return *middle;
}

double percentile(std::vector<double> values, double fraction) {
    if (values.empty()) {
        return 0.0;
    }
    const auto index = static_cast<std::size_t>(static_cast<double>(values.size() - 1) * fraction);
    const auto nth = values.begin() + static_cast<std::ptrdiff_t>(index);
    std::ranges::nth_element(values, nth);
    return *nth;
}

/// Per-call nanoseconds of `count` invocations of `body`, after `warmup` untimed ones.
template <typename F>
std::vector<double> timeCalls(std::uint32_t warmup, std::uint32_t samples, F& body) {
    for (std::uint32_t i = 0; i < warmup; ++i) {
        body();
    }
    std::vector<double> nanos;
    nanos.reserve(samples);
    for (std::uint32_t i = 0; i < samples; ++i) {
        const auto start = std::chrono::steady_clock::now();
        body();
        const auto elapsed = std::chrono::steady_clock::now() - start;
        nanos.push_back(std::chrono::duration<double, std::nano>(elapsed).count());
    }
    return nanos;
}

void report(std::string_view name, std::uint32_t entities, std::uint32_t bodies,
            const std::vector<double>& nanos) {
    std::println("bench name={} entities={} bodies={} n={} median_us={:.3f} p95_us={:.3f}", name,
                 entities, bodies, nanos.size(), median(nanos) / 1000.0,
                 percentile(nanos, 0.95) / 1000.0);
}

int measure(std::uint32_t entities, std::uint32_t bodies, std::uint32_t warmup,
            std::uint32_t samples) {
    const Registry registry = buildRegistry(entities, bodies);
    World world = mustWorld(World::create(registry), "World::create");

    // A sink keeps the optimizer from eliding the measured work.
    std::uint64_t sink = 0;
    const auto canonicalBody = [&] {
        kagami::BinaryWriter out;
        registry.writeCanonical(out);
        sink += out.size();
    };
    const auto hashBody = [&] { sink += world.stateHash(); };
    const auto snapshotBody = [&] { sink += world.snapshot().physics.size(); };
    const auto transactionBody = [&] {
        must(world.begin(), "begin");
        must(world.rollback(), "rollback");
    };

    const std::vector<double> canonical = timeCalls(warmup, samples, canonicalBody);
    const std::vector<double> hash = timeCalls(warmup, samples, hashBody);
    const std::vector<double> snapshot = timeCalls(warmup, samples, snapshotBody);
    const std::vector<double> transaction = timeCalls(warmup, samples, transactionBody);

    std::println("bench sink={}", sink);
    report("canonical", entities, bodies, canonical);
    report("hash", entities, bodies, hash);
    report("snapshot", entities, bodies, snapshot);
    report("begin_rollback", entities, bodies, transaction);
    std::println("bench peak_rss_bytes={}", peakRssBytes());
    return 0;
}

int printBytes(std::uint32_t entities, std::uint32_t bodies) {
    const Registry registry = buildRegistry(entities, bodies);
    const World world = mustWorld(World::create(registry), "World::create");
    kagami::BinaryWriter canonical;
    registry.writeCanonical(canonical);
    std::println("bytes canonical_size={} canonical_hash={:016x} state_hash={:016x}",
                 canonical.size(), kagami::hash64(canonical.view()), world.stateHash());
    return 0;
}

std::uint32_t countArg(std::string_view text, std::string_view what) {
    std::uint32_t value = 0;
    // MSVC lacks the from_chars overload taking string_view iterators, so use the pointer range.
    const char* const begin = text.data();
    const char* const end =
        begin + text.size(); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    const auto [ptr, error] = std::from_chars(begin, end, value);
    if (error != std::errc{} || ptr != end) {
        die(std::format("{} must be a number, got '{}'", what, text));
    }
    return value;
}

} // namespace

namespace {

int run(std::span<const char* const> args) {
    if (args.empty()) {
        die("usage: kagami_canonical_bench <entities> <bodies> [warmup] [samples]\n"
            "       kagami_canonical_bench --bytes <entities> <bodies>");
    }
    if (args[0] == std::string_view{"--bytes"}) {
        if (args.size() != 3) {
            die("--bytes takes <entities> <bodies>");
        }
        return printBytes(countArg(args[1], "entities"), countArg(args[2], "bodies"));
    }
    if (args.size() < 2 || args.size() > 4) {
        die("usage: kagami_canonical_bench <entities> <bodies> [warmup] [samples]");
    }
    const std::uint32_t entities = countArg(args[0], "entities");
    const std::uint32_t bodies = countArg(args[1], "bodies");
    if (bodies > entities) {
        die("bodies cannot exceed entities");
    }
    const std::uint32_t warmup = args.size() > 2 ? countArg(args[2], "warmup") : 20;
    const std::uint32_t samples = args.size() > 3 ? countArg(args[3], "samples") : 200;
    return measure(entities, bodies, warmup, samples);
}

} // namespace

int main(int argc, char** argv) noexcept {
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic): argv is the C entry contract.
    const std::span<char* const> raw(argv, static_cast<std::size_t>(argc));
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    // Any exception escaping run() means the harness itself is broken; report and fail. The
    // handler is deliberately outside a try in main's noexcept contract, so format a fixed
    // message instead of the exception text (formatting may throw again on a broken stderr).
    try {
        return run(std::span<const char* const>(raw).subspan(1));
    } catch (...) {
        static_cast<void>(std::fputs("canonical_bench: unexpected exception\n", stderr));
        return 1;
    }
}
