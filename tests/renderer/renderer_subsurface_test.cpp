// SPDX-License-Identifier: Apache-2.0
// Ray-traced subsurface scattering (docs/rendering.md §14): Burley disk-projection probes in the
// reference path tracer and the real-time subsurface pass. Gate: a thin slab lit from behind
// glows through within 5 % of the reference's luminance, and so does the same slab lit from the
// front.

#include "renderer_fixtures.hpp"

#include <doctest/doctest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace kagami::test {
namespace {

using renderer::Accumulation;
using renderer::Readback;

constexpr platform::Extent kExtent{.width = 128, .height = 96};

/// Mean luminance (Rec.2020 Y) over the central window the slab covers.
[[nodiscard]] double slabLuminance(const renderer::FrameReadback& r) {
    double sum = 0.0;
    std::size_t count = 0;
    for (std::uint32_t y = 36; y < 60; ++y) {
        for (std::uint32_t x = 48; x < 80; ++x) {
            const std::size_t i = ((std::size_t{y} * r.width) + x) * 4;
            sum += (0.2627 * r.radiance[i]) + (0.6780 * r.radiance[i + 1]) +
                   (0.0593 * r.radiance[i + 2]);
            ++count;
        }
    }
    return sum / static_cast<double>(count);
}

} // namespace

TEST_CASE("M6 subsurface gate: a thin slab lit from behind and from the front") {
    const RendererFixture f;
    const renderer::MeshId box = f.addMesh(makeBox());
    // A 1 cm wax-like slab with a red-heavy mean free path, 2 m in front of the camera.
    const renderer::MaterialId wax = f.addMaterial({.baseColorFactor = {0.9F, 0.7F, 0.55F, 1.0F},
                                                    .metallic = 0.0F,
                                                    .roughness = 0.5F,
                                                    .subsurfaceRadius = {0.03F, 0.015F, 0.008F}});
    const renderer::Placement slab = placeAt({0.0, 0.0, -2.0}, {1.2F, 1.2F, 0.01F});
    const std::array instances{
        renderer::InstanceDesc{.mesh = box, .material = wax, .current = slab, .previous = slab}};
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 0.0});
    const auto render = [&](const Quat& sun, Accumulation mode, bool subsurface) {
        const std::array lights{
            renderer::LightDesc{.type = renderer::LightType::Directional,
                                .placement = placeAt({}, {1.0F, 1.0F, 1.0F}, sun),
                                .intensity = 8.0F,
                                .angularRadius = 0.004654F}};
        const renderer::FrameDesc frame{.camera = camera,
                                        .previousCamera = camera,
                                        .instances = instances,
                                        .lights = lights,
                                        .environment = {.radiance = {0.02F, 0.02F, 0.02F}},
                                        .accumulation = mode,
                                        .subsurface = subsurface};
        return slabLuminance(f.render(frame, {.extent = kExtent, .readbacks = Readback::Radiance},
                                      mode == Accumulation::Converge ? 1024 : 64));
    };

    // Sunlight travelling towards the camera (+Z) at 20 degrees off the slab normal, then from
    // the camera's side.
    struct View {
        std::string_view name;
        Quat sun;
        bool backlit = false;
    };
    const std::array views{View{.name = "behind",
                                .sun = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, kPi + 0.35F),
                                .backlit = true},
                           View{.name = "front",
                                .sun = quatFromAxisAngle({0.0F, 1.0F, 0.0F}, 0.35F),
                                .backlit = false}};
    for (const View& view : views) {
        CAPTURE(view.name);
        const double reference = render(view.sun, Accumulation::Converge, true);
        const double realtime = render(view.sun, Accumulation::Temporal, true);
        const double lambert = render(view.sun, Accumulation::Temporal, false);
        MESSAGE("sun " << view.name << ": reference " << reference << ", real time " << realtime
                       << ", Lambert " << lambert);
        CHECK(realtime == doctest::Approx(reference).epsilon(0.05));
        if (view.backlit) {
            // Without SSS only the faint environment lights the front face.
            CHECK(reference > 4.0 * lambert);
        }
    }
}

} // namespace kagami::test
