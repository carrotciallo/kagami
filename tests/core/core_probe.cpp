// SPDX-License-Identifier: Apache-2.0
// Process-level probes for core:
//   determinism  prints a digest of PRNG, clock, color and photometric outputs; the
//                determinism test runs this in several processes and requires equal digests.
//   assert [LOG] triggers KAGAMI_ASSERT so the test can check the report, also in the log file
//                LOG, and the abort.

#include <kagami/core/assert.hpp>
#include <kagami/core/clock.hpp>
#include <kagami/core/color.hpp>
#include <kagami/core/log.hpp>
#include <kagami/core/log_file.hpp>
#include <kagami/core/math.hpp>
#include <kagami/core/random.hpp>

#include <bit>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

namespace {

class Digest {
public:
    void add(std::uint64_t value) noexcept {
        for (int i = 0; i < 8; ++i) {
            hash_ ^= (value >> (static_cast<unsigned>(i) * 8U)) & 0xFFU;
            hash_ *= 0x100000001B3ULL;
        }
    }
    void add(double value) noexcept { add(std::bit_cast<std::uint64_t>(value)); }
    void add(float value) noexcept { add(std::uint64_t{std::bit_cast<std::uint32_t>(value)}); }
    [[nodiscard]] std::uint64_t value() const noexcept { return hash_; }

private:
    std::uint64_t hash_ = 0xCBF29CE484222325ULL; // FNV-1a 64
};

std::uint64_t determinismDigest() {
    Digest digest;

    kagami::Pcg32 rng(0x5EEDU, 3U);
    for (int i = 0; i < 100'000; ++i) {
        digest.add(std::uint64_t{rng.nextU32()});
        digest.add(rng.nextFloat01());
        digest.add(rng.nextDouble01());
        digest.add(std::uint64_t{rng.nextBounded(1000)});
    }

    kagami::FixedStepClock clock(60);
    kagami::Pcg32 frameTimes(9U, 9U);
    for (int frame = 0; frame < 10'000; ++frame) {
        digest.add(std::uint64_t{clock.advance(4'000'000U + frameTimes.nextBounded(30'000'000U))});
        digest.add(clock.interpolationAlpha());
    }

    for (const auto* matrix : {&kagami::color::kRec709ToRec2020, &kagami::color::kRec2020ToAp0}) {
        for (const auto& row : matrix->m) {
            for (const double v : row) {
                digest.add(v);
            }
        }
    }
    for (int i = 1; i <= 1000; ++i) {
        const double lumens = 10.0 * i;
        digest.add(kagami::color::pointLightCandelaFromLumens(lumens));
        digest.add(kagami::color::spotLightCandelaFromLumens(lumens, 0.001 * i));
        const kagami::Vec3d p{1.0e5 + (0.37 * i), -3.0 * i, 2.0e5 - (0.11 * i)};
        const kagami::Vec3 rel = kagami::toCameraRelative(p, {1.0e5, 0.0, 2.0e5});
        digest.add(rel.x);
        digest.add(rel.y);
        digest.add(rel.z);
    }
    return digest.value();
}

} // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): only std::bad_alloc can escape, which terminates.
int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    const std::string_view mode = args.size() > 1 ? std::string_view(args[1]) : "";
    if (mode == "determinism") {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): fixed hex probe output format
        std::printf("digest=%016llx\n", static_cast<unsigned long long>(determinismDigest()));
        return 0;
    }
    if (mode == "assert") {
        if (args.size() > 2 && !kagami::logToFile(args[2])) {
            return 0;
        }
        kagami::logError("an error before it, number {}", kagami::loggedErrors() + 1);
        const volatile int zero = 0;
        KAGAMI_ASSERT(zero == 1, "probe-triggered assertion");
        return 0;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,cert-err33-c): best-effort usage diagnostic
    std::fprintf(stderr, "usage: kagami_core_probe determinism|assert [LOG]\n");
    return 2;
}
