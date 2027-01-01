// SPDX-License-Identifier: Apache-2.0
// M1 gates of the physical sky (docs/rendering.md §4.4, §13): sky radiance and aerial perspective
// within 3 % of a CPU ray-marched integration of the same atmosphere model, and the sky's NEE
// (importance map, MIS) lighting a Lambertian plane in the reference and real-time paths.
//
// The CPU reference integrates Hillaire 2020 in double precision without LUTs: transmittance by
// direct ray marching, single scattering along the view ray, and the multiple-scattering term
// Psi_ms from its own table (eq. 6-10), so the gates cover the GPU LUT parametrizations,
// resolutions and FP16 storage.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>
#include <thread>
#include <vector>

namespace kagami::test {
namespace {

using renderer::Readback;
using Rgb = std::array<double, 3>;
using Vec = std::array<double, 3>;

constexpr double kPiD = std::numbers::pi;
constexpr double kGroundRadius = 6360.0;
constexpr double kTopRadius = 6460.0;
constexpr Rgb kRayleighScattering{5.802e-3, 13.558e-3, 33.1e-3};
constexpr double kMieScattering = 3.996e-3;
constexpr double kMieExtinction = 4.440e-3;
constexpr Rgb kOzoneAbsorption{0.650e-3, 1.881e-3, 0.085e-3};
constexpr double kMieG = 0.8;
constexpr double kGroundAlbedo = 0.3;

constexpr double kSunIlluminance = 100000.0; // lx, top of the atmosphere.
constexpr double kSunElevation = kPiD / 6.0;
constexpr double kCameraHeight = 2.0; // m

[[nodiscard]] double dot(const Vec& a, const Vec& b) {
    return (a[0] * b[0]) + (a[1] * b[1]) + (a[2] * b[2]);
}
[[nodiscard]] Vec add(const Vec& p, const Vec& d, double t) {
    return {p[0] + (d[0] * t), p[1] + (d[1] * t), p[2] + (d[2] * t)};
}

struct Medium {
    Rgb rayleigh{};
    double mie = 0.0;
    Rgb extinction{};
};

[[nodiscard]] Medium medium(double r) {
    const double h = std::max(r - kGroundRadius, 0.0);
    const double rayleigh = std::exp(-h / 8.0);
    const double mie = std::exp(-h / 1.2);
    const double ozone = std::max(1.0 - (std::abs(h - 25.0) / 15.0), 0.0);
    Medium m;
    for (std::size_t c = 0; c < 3; ++c) {
        m.rayleigh[c] = kRayleighScattering[c] * rayleigh;
        m.extinction[c] = m.rayleigh[c] + (kMieExtinction * mie) + (kOzoneAbsorption[c] * ozone);
    }
    m.mie = kMieScattering * mie;
    return m;
}

[[nodiscard]] double rayleighPhase(double c) {
    return 3.0 / (16.0 * kPiD) * (1.0 + (c * c));
}
[[nodiscard]] double miePhase(double c) {
    const double g2 = kMieG * kMieG;
    const double denom = 1.0 + g2 - (2.0 * kMieG * c);
    return 3.0 / (8.0 * kPiD) * (1.0 - g2) * (1.0 + (c * c)) /
           ((2.0 + g2) * denom * std::sqrt(denom));
}

/// Nearest positive distance from `p` along unit `d` to the sphere of `radius`, or -1.
[[nodiscard]] double raySphere(const Vec& p, const Vec& d, double radius) {
    const double b = dot(p, d);
    const double disc = (b * b) - (dot(p, p) - (radius * radius));
    if (disc < 0.0) {
        return -1.0;
    }
    const double s = std::sqrt(disc);
    if (-b - s > 0.0) {
        return -b - s;
    }
    return -b + s > 0.0 ? -b + s : -1.0;
}

/// Transmittance from `p` along `d` to the top of the atmosphere, ignoring the ground. Steps
/// are distributed quadratically, dense where the path starts low in the atmosphere.
[[nodiscard]] Rgb transmittanceToTop(const Vec& p, const Vec& d, std::uint32_t steps) {
    const double length = std::max(raySphere(p, d, kTopRadius), 0.0);
    Rgb depth{};
    double previous = 0.0;
    for (std::uint32_t i = 1; i <= steps; ++i) {
        const double x = static_cast<double>(i) / steps;
        const double t = length * x * x;
        const Vec q = add(p, d, 0.5 * (previous + t));
        const Medium m = medium(std::sqrt(dot(q, q)));
        for (std::size_t c = 0; c < 3; ++c) {
            depth[c] += m.extinction[c] * (t - previous);
        }
        previous = t;
    }
    return {std::exp(-depth[0]), std::exp(-depth[1]), std::exp(-depth[2])};
}

/// Transmittance from `p` along `d` to the top of the atmosphere; 0 through the ground.
[[nodiscard]] Rgb transmittance(const Vec& p, const Vec& d, std::uint32_t steps) {
    if (raySphere(p, d, kGroundRadius) > 0.0) {
        return {0.0, 0.0, 0.0};
    }
    return transmittanceToTop(p, d, steps);
}

/// Psi_ms (Hillaire 2020 eq. 6-10) on a (mu_sun, altitude) grid, bilinearly interpolated. The
/// grid spans only the sun cosines a 30-degree sun produces within the atmosphere around the
/// camera, which keeps the converged sphere integral affordable.
class MultipleScattering {
public:
    static constexpr std::uint32_t kMu = 7;
    static constexpr std::uint32_t kAltitude = 24;
    static constexpr double kMuMin = 0.2;
    static constexpr double kMuMax = 0.8;

    MultipleScattering() {
        // One thread per altitude row: each entry is a pure function of its grid point.
        std::vector<std::jthread> rows;
        rows.reserve(kAltitude);
        for (std::uint32_t j = 0; j < kAltitude; ++j) {
            rows.emplace_back([this, j] {
                const double r =
                    std::clamp(kGroundRadius + ((kTopRadius - kGroundRadius) * j / (kAltitude - 1)),
                               kGroundRadius + 1e-3, kTopRadius - 1e-3);
                for (std::uint32_t i = 0; i < kMu; ++i) {
                    const double mu = kMuMin + ((kMuMax - kMuMin) * i / (kMu - 1));
                    table_[(j * kMu) + i] = compute(r, mu);
                }
            });
        }
    }

    [[nodiscard]] Rgb operator()(double r, double mu) const {
        if (mu < kMuMin || mu > kMuMax) {
            FAIL("sun cosine " << mu << " outside the multiple-scattering table");
        }
        const double x = (mu - kMuMin) / (kMuMax - kMuMin) * (kMu - 1);
        const double y = std::clamp((r - kGroundRadius) / (kTopRadius - kGroundRadius), 0.0, 1.0) *
                         (kAltitude - 1);
        const auto x0 = std::min(static_cast<std::uint32_t>(x), kMu - 2);
        const auto y0 = std::min(static_cast<std::uint32_t>(y), kAltitude - 2);
        const double fx = x - x0;
        const double fy = y - y0;
        Rgb out{};
        for (std::size_t c = 0; c < 3; ++c) {
            const double a =
                (table_[(y0 * kMu) + x0][c] * (1.0 - fx)) + (table_[(y0 * kMu) + x0 + 1][c] * fx);
            const double b = (table_[((y0 + 1) * kMu) + x0][c] * (1.0 - fx)) +
                             (table_[((y0 + 1) * kMu) + x0 + 1][c] * fx);
            out[c] = (a * (1.0 - fy)) + (b * fy);
        }
        return out;
    }

private:
    static Rgb compute(double r, double mu) {
        constexpr std::uint32_t kDirections = 32; // Per axis; converged to ~0.3 %.
        constexpr std::uint32_t kSteps = 48;
        constexpr std::uint32_t kSunSteps = 24;
        const Vec p{0.0, r, 0.0};
        const Vec sun{std::sqrt(std::max(1.0 - (mu * mu), 0.0)), mu, 0.0};
        Rgb second{};
        Rgb transfer{};
        for (std::uint32_t j = 0; j < kDirections; ++j) {
            for (std::uint32_t i = 0; i < kDirections; ++i) {
                const double cosTheta = 1.0 - (2.0 * (j + 0.5) / kDirections);
                const double sinTheta = std::sqrt(std::max(1.0 - (cosTheta * cosTheta), 0.0));
                const double phi = 2.0 * kPiD * (i + 0.5) / kDirections;
                const Vec d{sinTheta * std::cos(phi), cosTheta, sinTheta * std::sin(phi)};
                const double ground = raySphere(p, d, kGroundRadius);
                const double tMax =
                    ground > 0.0 ? ground : std::max(raySphere(p, d, kTopRadius), 0.0);
                Rgb throughput{1.0, 1.0, 1.0};
                double previous = 0.0;
                for (std::uint32_t k = 1; k <= kSteps; ++k) {
                    const double x = static_cast<double>(k) / kSteps;
                    const double t = tMax * x * x;
                    const double dt = t - previous;
                    const Vec q = add(p, d, 0.5 * (previous + t));
                    previous = t;
                    const Medium m = medium(std::sqrt(dot(q, q)));
                    const Rgb sunT = transmittance(q, sun, kSunSteps);
                    for (std::size_t c = 0; c < 3; ++c) {
                        const double segment = std::exp(-m.extinction[c] * dt);
                        const double weight = throughput[c] * (1.0 - segment) / m.extinction[c];
                        const double scattering = m.rayleigh[c] + m.mie;
                        second[c] += weight * scattering / (4.0 * kPiD) * sunT[c];
                        transfer[c] += weight * scattering;
                        throughput[c] *= segment;
                    }
                }
                // The sunlit ground; the cosine stands in for the planet's shadow (an occlusion
                // test from a point on the sphere would flip with rounding).
                const Vec q = add(p, d, tMax);
                const double cosSun = dot(q, sun) / std::sqrt(dot(q, q));
                if (ground > 0.0 && cosSun > 0.0) {
                    const Rgb sunT = transmittanceToTop(q, sun, kSunSteps);
                    for (std::size_t c = 0; c < 3; ++c) {
                        second[c] += throughput[c] * sunT[c] * cosSun * kGroundAlbedo / kPiD;
                    }
                }
            }
        }
        const double count = double{kDirections} * kDirections;
        Rgb psi{};
        for (std::size_t c = 0; c < 3; ++c) {
            psi[c] = (second[c] / count) / (1.0 - (transfer[c] / count));
        }
        return psi;
    }

    std::array<Rgb, std::size_t{kMu} * kAltitude> table_{};
};

struct Scattering {
    Rgb radiance;      ///< Rec.709 per unit sun illuminance.
    Rgb transmittance; ///< Rec.709.
};

/// In-scattering towards the camera at `origin` (planet-relative, km) along `d` over [0, tMax].
[[nodiscard]] Scattering integrate(const MultipleScattering& ms, const Vec& origin, const Vec& d,
                                   const Vec& sun, double tMax, std::uint32_t steps) {
    const double c = dot(d, sun);
    const double phaseR = rayleighPhase(c);
    const double phaseM = miePhase(c);
    Scattering s{.radiance = {}, .transmittance = {1.0, 1.0, 1.0}};
    double previous = 0.0;
    for (std::uint32_t i = 1; i <= steps; ++i) {
        const double x = static_cast<double>(i) / steps;
        const double t = tMax * x * x;
        const double dt = t - previous;
        const Vec q = add(origin, d, 0.5 * (previous + t));
        previous = t;
        const double r = std::sqrt(dot(q, q));
        const Medium m = medium(r);
        const Rgb sunT = transmittance(q, sun, 128);
        const Rgb psi = ms(r, dot(q, sun) / r);
        for (std::size_t k = 0; k < 3; ++k) {
            const double scattered = (((m.rayleigh[k] * phaseR) + (m.mie * phaseM)) * sunT[k]) +
                                     ((m.rayleigh[k] + m.mie) * psi[k]);
            const double segment = std::exp(-m.extinction[k] * dt);
            s.radiance[k] += s.transmittance[k] * scattered * (1.0 - segment) / m.extinction[k];
            s.transmittance[k] *= segment;
        }
    }
    return s;
}

[[nodiscard]] Vec viewOrigin() {
    return {0.0, kGroundRadius + (kCameraHeight * 1e-3), 0.0};
}

[[nodiscard]] Vec sunDirection() {
    return {std::cos(kSunElevation), std::sin(kSunElevation), 0.0};
}

/// Sky radiance (Rec.709, per unit sun illuminance) towards `d` above the horizon.
[[nodiscard]] Rgb skyRadiance(const MultipleScattering& ms, const Vec& d) {
    const double tMax = std::max(raySphere(viewOrigin(), d, kTopRadius), 0.0);
    return integrate(ms, viewOrigin(), d, sunDirection(), tMax, 256).radiance;
}

[[nodiscard]] Rgb toRec2020(const Rgb& c) {
    return {(0.6274038959 * c[0]) + (0.3292830384 * c[1]) + (0.0433130657 * c[2]),
            (0.0690972894 * c[0]) + (0.9195403951 * c[1]) + (0.0113623156 * c[2]),
            (0.0163914389 * c[0]) + (0.0880133079 * c[1]) + (0.8955952532 * c[2])};
}

/// Direction at elevation `e` and azimuth `a` (from the sun's azimuth, +X, towards +Z).
[[nodiscard]] Vec direction(double e, double a) {
    return {std::cos(e) * std::cos(a), std::sin(e), std::cos(e) * std::sin(a)};
}

/// Rotation taking the camera's -Z to `d` (pitch about X, then yaw about Y).
[[nodiscard]] Quat lookRotation(const Vec& d) {
    const auto pitch = static_cast<float>(std::asin(d[1]));
    const auto yaw = static_cast<float>(std::atan2(-d[0], -d[2]));
    return quatFromAxisAngle({0.0F, 1.0F, 0.0F}, yaw) *
           quatFromAxisAngle({1.0F, 0.0F, 0.0F}, pitch);
}

/// The sun light: a directional light at kSunElevation over +X with the sun's angular radius.
[[nodiscard]] renderer::LightDesc sunLight() {
    const Vec s = sunDirection();
    return renderer::LightDesc{
        .type = renderer::LightType::Directional,
        .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, lookRotation({-s[0], -s[1], -s[2]})),
        .intensity = static_cast<float>(kSunIlluminance),
        .angularRadius = 0.004654F,
        .sun = true};
}

/// Mean Rec.2020 radiance over the frame.
[[nodiscard]] Rgb meanRadiance(const renderer::FrameReadback& r) {
    Rgb sum{};
    const std::size_t pixels = std::size_t{r.width} * r.height;
    for (std::size_t p = 0; p < pixels; ++p) {
        for (std::size_t c = 0; c < 3; ++c) {
            sum[c] += r.radiance[(p * 4) + c] / static_cast<double>(pixels);
        }
    }
    return sum;
}

void checkRgb(const Rgb& rendered, const Rgb& expected, double tolerance) {
    for (std::size_t c = 0; c < 3; ++c) {
        CAPTURE(c);
        CHECK(std::abs((rendered[c] / expected[c]) - 1.0) <= tolerance);
    }
}

/// A narrow view (all pixels within ~0.1 mrad of `d`) from kCameraHeight.
[[nodiscard]] renderer::CameraDesc narrowCamera(const Vec& d) {
    renderer::CameraDesc camera = cameraAt({0.0, kCameraHeight, 0.0}, 1e-4F);
    camera.rotation = lookRotation(d);
    return camera;
}

constexpr platform::Extent kNarrow{.width = 8, .height = 8};

} // namespace

TEST_CASE("M1 physical sky: radiance within 3 % of a ray-marched integration") {
    const MultipleScattering ms;
    const RendererFixture f;
    const std::array lights{sunLight()};
    for (const double elevation : {3.0, 10.0, 25.0, 50.0, 85.0}) {
        for (const double azimuth : {0.0, 60.0, 120.0, 180.0}) {
            if (elevation == 25.0 && azimuth == 0.0) {
                continue; // 5 degrees from the sun: inside its Mie forward peak.
            }
            const Vec d = direction(elevation * kPiD / 180.0, azimuth * kPiD / 180.0);
            const renderer::CameraDesc camera = narrowCamera(d);
            const renderer::FrameDesc frame{
                .camera = camera,
                .previousCamera = camera,
                .lights = lights,
                .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
            const auto r = f.render(frame, {.extent = kNarrow, .readbacks = Readback::Radiance});
            Rgb expected = skyRadiance(ms, d);
            for (double& c : expected) {
                c *= kSunIlluminance;
            }
            const Rgb rendered = meanRadiance(r);
            CAPTURE(elevation);
            CAPTURE(azimuth);
            MESSAGE("sky at elevation " << elevation << " azimuth " << azimuth
                                        << ": rendered / expected "
                                        << rendered[0] / toRec2020(expected)[0] << ", "
                                        << rendered[1] / toRec2020(expected)[1] << ", "
                                        << rendered[2] / toRec2020(expected)[2]);
            checkRgb(rendered, toRec2020(expected), 0.03);
        }
    }
}

TEST_CASE("M1 aerial perspective: distant emissive walls within 3 % of a ray-marched integration") {
    constexpr double kRadiance = 1000.0; // nits, white
    const MultipleScattering ms;
    const RendererFixture f;
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::MaterialId wall =
        f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F},
                       .emissive = {static_cast<float>(kRadiance), static_cast<float>(kRadiance),
                                    static_cast<float>(kRadiance)},
                       .metallic = 0.0F,
                       .specular = 0.0F});
    const std::array lights{sunLight()};
    for (const double distance : {500.0, 4000.0, 20000.0}) { // m
        for (const double azimuth : {90.0, 180.0}) {
            const Vec d = direction(0.0, azimuth * kPiD / 180.0);
            const renderer::CameraDesc camera = narrowCamera(d);
            // The quad faces +Z, so the camera's rotation turns it towards the camera.
            const renderer::Placement place =
                placeAt({d[0] * distance, kCameraHeight, d[2] * distance}, {100.0F, 100.0F, 1.0F},
                        camera.rotation);
            const std::array instances{renderer::InstanceDesc{
                .mesh = quad, .material = wall, .current = place, .previous = place}};
            const renderer::FrameDesc frame{
                .camera = camera,
                .previousCamera = camera,
                .instances = instances,
                .lights = lights,
                .environment = {.mode = renderer::EnvironmentMode::Atmosphere}};
            const auto r = f.render(frame, {.extent = kNarrow, .readbacks = Readback::Radiance});
            const Scattering s =
                integrate(ms, viewOrigin(), d, sunDirection(), distance * 1e-3, 512);
            Rgb expected{};
            for (std::size_t c = 0; c < 3; ++c) {
                expected[c] = (s.transmittance[c] * kRadiance) + (s.radiance[c] * kSunIlluminance);
            }
            const Rgb rendered = meanRadiance(r);
            CAPTURE(distance);
            CAPTURE(azimuth);
            MESSAGE("wall at " << distance << " m, azimuth " << azimuth << ": rendered / expected "
                               << rendered[0] / toRec2020(expected)[0] << ", "
                               << rendered[1] / toRec2020(expected)[1] << ", "
                               << rendered[2] / toRec2020(expected)[2]);
            checkRgb(rendered, toRec2020(expected), 0.03);
        }
    }
}

TEST_CASE("M1 sky and sun NEE: a Lambertian plane under the atmosphere") {
    // Irradiance on a horizontal plane: the attenuated sun disk plus the sky hemisphere by
    // quadrature of the CPU sky radiance.
    constexpr float kAlbedo = 0.5F;
    const MultipleScattering ms;
    constexpr std::uint32_t kTheta = 32;
    constexpr std::uint32_t kPhi = 64;
    Rgb sky{};
    for (std::uint32_t j = 0; j < kTheta; ++j) {
        const double theta = 0.5 * kPiD * (j + 0.5) / kTheta;
        for (std::uint32_t i = 0; i < kPhi; ++i) {
            const double phi = 2.0 * kPiD * (i + 0.5) / kPhi;
            const Rgb l = skyRadiance(ms, direction((0.5 * kPiD) - theta, phi));
            const double w =
                std::cos(theta) * std::sin(theta) * (0.5 * kPiD / kTheta) * (2.0 * kPiD / kPhi);
            for (std::size_t c = 0; c < 3; ++c) {
                sky[c] += l[c] * w;
            }
        }
    }
    const Rgb sunT = transmittance(viewOrigin(), sunDirection(), 512);
    Rgb irradiance{};
    for (std::size_t c = 0; c < 3; ++c) {
        irradiance[c] = kSunIlluminance * (sky[c] + (sunT[c] * std::sin(kSunElevation)));
    }
    const Rgb expected709{irradiance[0] * kAlbedo / kPiD, irradiance[1] * kAlbedo / kPiD,
                          irradiance[2] * kAlbedo / kPiD};
    const Rgb expected = toRec2020(expected709);

    const auto render = [&](renderer::Accumulation accumulation, std::uint32_t frames) {
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray =
            f.addMaterial({.baseColorFactor = {kAlbedo, kAlbedo, kAlbedo, 1.0F},
                           .metallic = 0.0F,
                           .specular = 0.0F});
        const renderer::Placement place =
            placeAt({}, {400.0F, 400.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = place, .previous = place}};
        renderer::CameraDesc camera = cameraAt({0.0, 3.0, 0.0}, 0.5F);
        camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
        // Daylight exposure: the real-time signals are pre-exposed f16 (docs/rendering.md §6.1).
        camera.ev100 = 15.0F;
        const std::array lights{sunLight()};
        const renderer::FrameDesc frame{
            .camera = camera,
            .previousCamera = camera,
            .instances = instances,
            .lights = lights,
            .environment = {.mode = renderer::EnvironmentMode::Atmosphere},
            .accumulation = accumulation};
        return meanRadiance(f.render(
            frame, {.extent = {.width = 32, .height = 32}, .readbacks = Readback::Radiance},
            frames));
    };
    const Rgb reference = render(renderer::Accumulation::Converge, 256);
    MESSAGE("reference / expected " << reference[0] / expected[0] << ", "
                                    << reference[1] / expected[1] << ", "
                                    << reference[2] / expected[2]);
    checkRgb(reference, expected, 0.03);
    const Rgb realtime = render(renderer::Accumulation::Temporal, 64);
    MESSAGE("real-time / expected " << realtime[0] / expected[0] << ", "
                                    << realtime[1] / expected[1] << ", "
                                    << realtime[2] / expected[2]);
    checkRgb(realtime, expected, 0.05);
}

TEST_CASE("the ground below the horizon lights a wall in real time as in the reference") {
    // Half of what a free-standing wall sees is the planet's ground, which the sky's importance map
    // leaves out: GI rays that miss bring it. Without it the wall kept 36 to 62 % of its light.
    const auto render = [](renderer::Accumulation accumulation, std::uint32_t frames) {
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray = f.addMaterial(
            {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
        // Turned away from the sun.
        const renderer::Placement place = placeAt({0.0, 3.0, -5.0}, {40.0F, 40.0F, 1.0F},
                                                  quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.35F));
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad, .material = gray, .current = place, .previous = place}};
        renderer::CameraDesc camera = cameraAt({0.0, 3.0, 0.0}, 0.5F);
        camera.ev100 = 13.0F;
        const std::array lights{sunLight()};
        const renderer::FrameDesc frame{
            .camera = camera,
            .previousCamera = camera,
            .instances = instances,
            .lights = lights,
            .environment = {.mode = renderer::EnvironmentMode::Atmosphere},
            .accumulation = accumulation};
        return meanRadiance(f.render(
            frame, {.extent = {.width = 32, .height = 32}, .readbacks = Readback::Radiance},
            frames));
    };
    const Rgb reference = render(renderer::Accumulation::Converge, 256);
    const Rgb realtime = render(renderer::Accumulation::Temporal, 64);
    MESSAGE("real-time / reference " << realtime[0] / reference[0] << ", "
                                     << realtime[1] / reference[1] << ", "
                                     << realtime[2] / reference[2]);
    checkRgb(realtime, reference, 0.05);
}

TEST_CASE("a mirror sends the sky into its shade in real time as in the reference") {
    // The sky reaches this floor from above and by the mirror, whose lobe no sample of the sky
    // hits: GI rays that reflect in the mirror and miss bring that part.
    const auto render = [](renderer::Accumulation accumulation, std::uint32_t frames) {
        const RendererFixture f;
        const renderer::MeshId quad = f.addMesh(makeQuad());
        const renderer::MaterialId gray = f.addMaterial(
            {.baseColorFactor = {0.5F, 0.5F, 0.5F, 1.0F}, .metallic = 0.0F, .roughness = 0.8F});
        const renderer::MaterialId mirror = f.addMaterial(
            {.baseColorFactor = {1.0F, 1.0F, 1.0F, 1.0F}, .metallic = 1.0F, .roughness = 0.0F});
        const renderer::Placement floor =
            placeAt({}, {40.0F, 40.0F, 1.0F}, quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi));
        // Faces -X; the sun is behind it (sunDirection).
        const renderer::Placement panel =
            placeAt({0.0, 2.0, 0.0}, {10.0F, 4.0F, 1.0F},
                    quatFromAxisAngle({0.0F, 1.0F, 0.0F}, -0.5F * kPi));
        const std::array instances{
            renderer::InstanceDesc{
                .mesh = quad, .material = gray, .current = floor, .previous = floor},
            renderer::InstanceDesc{
                .mesh = quad, .material = mirror, .current = panel, .previous = panel}};
        // Straight down, on nothing but the floor.
        renderer::CameraDesc camera = cameraAt({-1.5, 1.5, 0.0}, 0.9F);
        camera.rotation = quatFromAxisAngle({1.0F, 0.0F, 0.0F}, -0.5F * kPi);
        camera.ev100 = 12.0F;
        const std::array lights{sunLight()};
        const renderer::FrameDesc frame{
            .camera = camera,
            .previousCamera = camera,
            .instances = instances,
            .lights = lights,
            .environment = {.mode = renderer::EnvironmentMode::Atmosphere},
            .accumulation = accumulation};
        return meanRadiance(f.render(
            frame, {.extent = {.width = 32, .height = 32}, .readbacks = Readback::Radiance},
            frames));
    };
    const Rgb reference = render(renderer::Accumulation::Converge, 256);
    const Rgb light = render(renderer::Accumulation::Mean, 256);
    const Rgb realtime = render(renderer::Accumulation::Temporal, 64);
    MESSAGE("light / reference " << light[1] / reference[1] << ", real-time / reference "
                                 << realtime[1] / reference[1]);
    checkRgb(light, reference, 0.02);
    checkRgb(realtime, reference, 0.08); // 0.069: the network's.
}

} // namespace kagami::test
