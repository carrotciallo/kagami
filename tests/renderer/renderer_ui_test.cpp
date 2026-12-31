// SPDX-License-Identifier: Apache-2.0
// UI composition (docs/ui.md §2, §3, gate G-compose): the quad batcher over a 3D frame and over
// a menu-only frame, against a CPU linear-light composite.

#include "renderer_fixtures.hpp"

#include <kagami/render_2d/quad_batcher.hpp>

#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

namespace kagami::test {
namespace {

using render_2d::QuadBatcher;
using render_2d::UiRect;
using Rgb = std::array<double, 3>;

constexpr platform::Extent kExtent{.width = 96, .height = 96};
constexpr std::uint32_t kWhite = 0xFFFFFFFFU;
constexpr float kPaperWhite = 203.0F;

[[nodiscard]] std::unique_ptr<QuadBatcher> makeBatcher(const RendererFixture& f) {
    return value(QuadBatcher::create(*f.device, KAGAMI_SHADER_DIR), "QuadBatcher::create");
}

[[nodiscard]] renderer::OverlayRecorder overlayOf(QuadBatcher& batcher) {
    return {.record =
                [](void* context, rg::RenderGraph& graph, rg::TextureId target,
                   platform::Extent extent) {
                    return static_cast<QuadBatcher*>(context)->record(graph, target, extent);
                },
            .context = &batcher};
}

[[nodiscard]] double srgbDecode(double v) {
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

/// Linear Rec.709 -> Rec.2020 (BT.2087), row by row.
constexpr std::array<Rgb, 3> kTo2020{{{0.6274038959, 0.3292830384, 0.0433130657},
                                      {0.0690972894, 0.9195403951, 0.0113623156},
                                      {0.0163914389, 0.0880133079, 0.8955952532}}};

[[nodiscard]] Rgb toRec2020(const Rgb& v) {
    Rgb out{};
    for (std::size_t r = 0; r < 3; ++r) {
        out.at(r) =
            (kTo2020.at(r)[0] * v[0]) + (kTo2020.at(r)[1] * v[1]) + (kTo2020.at(r)[2] * v[2]);
    }
    return out;
}

/// A pixel-aligned solid quad of the test card.
struct Patch {
    std::uint32_t x, y, width, height;
    std::uint32_t color;
};

constexpr std::array kPatches{
    Patch{0, 0, 96, 12, kWhite},      // White at alpha 1.
    Patch{0, 14, 96, 12, 0xFFFFFF40}, // White at 25, 50 and 75 %.
    Patch{0, 28, 96, 12, 0xFFFFFF80}, Patch{0, 42, 96, 12, 0xFFFFFFC0},
    Patch{0, 56, 96, 12, 0xD03010A0}, // Colors, overlapping: drawn in order.
    Patch{20, 62, 50, 12, 0x2060E080}};

/// Gray ramp image, one texel per pixel; its lower half has alpha 0.5.
constexpr std::uint32_t kRampWidth = 64;
constexpr std::uint32_t kRampHeight = 8;
constexpr std::uint32_t kRampX = 16;
constexpr std::uint32_t kRampY = 80;

[[nodiscard]] bool onRamp(std::uint32_t x, std::uint32_t y) {
    return x >= kRampX && x < kRampX + kRampWidth && y >= kRampY && y < kRampY + kRampHeight;
}

[[nodiscard]] std::array<std::uint8_t, 4> rampTexel(std::uint32_t x, std::uint32_t y) {
    const auto gray = static_cast<std::uint8_t>(x * 255 / (kRampWidth - 1));
    return {gray, gray, gray, y < kRampHeight / 2 ? std::uint8_t{255} : std::uint8_t{128}};
}

[[nodiscard]] rhi::TextureHandle uploadRamp(rhi::Device& device) {
    std::vector<std::uint8_t> texels;
    for (std::uint32_t y = 0; y < kRampHeight; ++y) {
        for (std::uint32_t x = 0; x < kRampWidth; ++x) {
            const auto texel = rampTexel(x, y);
            texels.insert(texels.end(), texel.begin(), texel.end());
        }
    }
    const rhi::BufferHandle staging = hostBuffer(device, texels.size(), rhi::MemoryLocation::Upload,
                                                 rhi::BufferUsage::TransferSrc, "ramp_staging");
    upload<std::uint8_t>(device, staging, texels);
    const rhi::TextureHandle texture = value(
        device.createTexture({.width = kRampWidth,
                              .height = kRampHeight,
                              .format = rhi::Format::Rgba8Srgb,
                              .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                              .debugName = "ramp"}),
        "createTexture");
    rg::RenderGraph graph(&device);
    runFrame(device, graph, [&](rg::RenderGraph& g) {
        const rg::BufferId source = importBuffer(g, staging, "ramp_staging");
        rg::TextureId target = g.importTexture(texture, {.name = "ramp"});
        auto pass =
            g.addPass("upload", rhi::QueueType::Graphics, [source, target](rg::PassContext& c) {
                c.commands().copyBufferToTexture(c.buffer(source), 0, c.texture(target));
            });
        pass.read(source, rg::Access::TransferSrc);
        target = pass.write(target, rg::Access::TransferDst);
        g.exportTexture(target,
                        {.access = rg::Access::SampledRead, .stages = rg::ShaderStages::Fragment});
        return rg::BufferId{};
    });
    device.destroyBuffer(staging);
    return texture;
}

void drawCard(QuadBatcher& batcher, rhi::TextureHandle ramp) {
    batcher.clear();
    for (const Patch& p : kPatches) {
        batcher.solid({static_cast<float>(p.x), static_cast<float>(p.y),
                       static_cast<float>(p.width), static_cast<float>(p.height)},
                      p.color);
    }
    batcher.image({kRampX, kRampY, kRampWidth, kRampHeight}, ramp);
}

struct Layer {
    Rgb encoded;
    double alpha;
};

/// The card's layers over pixel (x, y), bottom to top.
[[nodiscard]] std::vector<Layer> cardLayers(std::uint32_t x, std::uint32_t y) {
    std::vector<Layer> layers;
    for (const Patch& p : kPatches) {
        if (x >= p.x && x < p.x + p.width && y >= p.y && y < p.y + p.height) {
            const auto channel = [&](unsigned shift) {
                return static_cast<double>((p.color >> shift) & 0xFFU) / 255.0;
            };
            layers.push_back({{channel(24), channel(16), channel(8)}, channel(0)});
        }
    }
    if (onRamp(x, y)) {
        const auto t = rampTexel(x - kRampX, y - kRampY);
        const double gray = t[0] / 255.0;
        layers.push_back({{gray, gray, gray}, t[3] / 255.0});
    }
    return layers;
}

/// Three emissive strips, dark, colored and bright, filling the frame.
[[nodiscard]] renderer::FrameReadback renderStrips(const RendererFixture& f,
                                                   rhi::DisplayEncoding encoding,
                                                   std::optional<renderer::OverlayRecorder> ui) {
    constexpr std::array<std::array<float, 3>, 3> kEmission{
        {{0.02F, 0.02F, 0.03F}, {1.2F, 0.3F, 0.1F}, {20.0F, 20.0F, 18.0F}}};
    const renderer::MeshId quad = f.addMesh(makeQuad());
    std::array<renderer::InstanceDesc, 3> instances{};
    for (std::size_t i = 0; i < instances.size(); ++i) {
        const renderer::MaterialId material = f.addMaterial(
            {.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = kEmission.at(i)});
        const renderer::Placement place =
            placeAt({(static_cast<double>(i) - 1.0) * 1.2, 0.0, 0.0}, {1.2F, 4.0F, 1.0F});
        instances.at(i) = {.mesh = quad, .material = material, .current = place, .previous = place};
    }
    renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    camera.ev100 = 0.0F;
    return f.render({.camera = camera,
                     .previousCamera = camera,
                     .instances = instances,
                     .directLighting = false,
                     .indirectLighting = false,
                     .accumulation = renderer::Accumulation::Converge},
                    {.extent = kExtent,
                     .encoding = encoding,
                     .readbacks = renderer::Readback::Display,
                     .overlay = ui,
                     .paperWhiteNits = kPaperWhite});
}

/// scRGB display values of a pixel, linear Rec.709.
[[nodiscard]] Rgb scrgbPixel(const renderer::FrameReadback& r, std::uint32_t x, std::uint32_t y) {
    return {scrgbAt(r, x, y, 0), scrgbAt(r, x, y, 1), scrgbAt(r, x, y, 2)};
}

/// Renders the overlay on a menu-only scRGB frame, UI white at 80 cd/m^2 (scRGB 1.0).
[[nodiscard]] renderer::FrameReadback renderMenu(const RendererFixture& f, QuadBatcher& batcher) {
    return f.render({}, {.extent = kExtent,
                         .encoding = rhi::DisplayEncoding::Scrgb,
                         .readbacks = renderer::Readback::Display,
                         .overlay = overlayOf(batcher),
                         .paperWhiteNits = 80.0F,
                         .scene = renderer::SceneMode::None});
}

/// Sum of the green channel: the area of white coverage in pixels.
[[nodiscard]] double coveredArea(const renderer::FrameReadback& r) {
    double area = 0.0;
    for (std::uint32_t y = 0; y < r.height; ++y) {
        for (std::uint32_t x = 0; x < r.width; ++x) {
            area += scrgbAt(r, x, y, 1);
        }
    }
    return area;
}

} // namespace

TEST_CASE("G-compose: UI composites over the scene in linear light (SDR)" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    const rhi::TextureHandle ramp = uploadRamp(*f.device);
    drawCard(*batcher, ramp);
    const auto scene = renderStrips(f, rhi::DisplayEncoding::Sdr, std::nullopt);
    const auto composed = renderStrips(f, rhi::DisplayEncoding::Sdr, overlayOf(*batcher));
    f.device->destroyTexture(ramp);

    int worst = 0;
    int worstEncodedBlend = 0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            const auto before = displayCode(scene, x, y);
            const auto after = displayCode(composed, x, y);
            const auto layers = cardLayers(x, y);
            for (std::size_t c = 0; c < 3; ++c) {
                double encoded = before.at(c) / 255.0;
                double linear = srgbDecode(encoded);
                for (const Layer& layer : layers) {
                    linear = std::lerp(linear, srgbDecode(layer.encoded.at(c)), layer.alpha);
                    encoded = std::lerp(encoded, layer.encoded.at(c), layer.alpha);
                }
                worst = std::max(worst, std::abs(after.at(c) - srgbEncode(linear)));
                worstEncodedBlend =
                    std::max(worstEncodedBlend,
                             std::abs(after.at(c) - static_cast<int>(std::lround(255 * encoded))));
            }
        }
    }
    CHECK(worst <= 1);
    CHECK(worstEncodedBlend > 20); // The gate tells the two kinds of blending apart.
    CHECK((displayCode(composed, 48, 6) == std::array{255, 255, 255}));
}

TEST_CASE("G-compose: UI composites over the scene in linear light (HDR10, scRGB)" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    const rhi::TextureHandle ramp = uploadRamp(*f.device);
    drawCard(*batcher, ramp);
    // HDR10 and scRGB share HUDlessColor, so the scRGB frame gives both their scene luminance.
    const auto scene = renderStrips(f, rhi::DisplayEncoding::Scrgb, std::nullopt);
    const auto pq = renderStrips(f, rhi::DisplayEncoding::Hdr10, overlayOf(*batcher));
    const auto scrgb = renderStrips(f, rhi::DisplayEncoding::Scrgb, overlayOf(*batcher));
    f.device->destroyTexture(ramp);

    int worstPq = 0;
    // Relative to one plus the brightest channel of the scene or the result: the half-float alpha
    // scales the scene, so its rounding error grows with the scene. Hardware decodes sRGB images to
    // within a fraction of a code value, so image pixels get their own bound.
    double worstScrgb = 0.0;
    double worstImage = 0.0;
    for (std::uint32_t y = 0; y < kExtent.height; ++y) {
        for (std::uint32_t x = 0; x < kExtent.width; ++x) {
            Rgb nits = scrgbPixel(scene, x, y); // Rec.709 at first.
            double brightest = std::ranges::max(nits);
            for (double& v : nits) {
                v *= 80.0;
            }
            for (const Layer& layer : cardLayers(x, y)) {
                for (std::size_t c = 0; c < 3; ++c) {
                    nits.at(c) = std::lerp(
                        nits.at(c), srgbDecode(layer.encoded.at(c)) * kPaperWhite, layer.alpha);
                }
            }
            brightest = std::max(brightest, std::ranges::max(nits) / 80.0);
            const auto code = displayCode(pq, x, y);
            const Rgb rec2020 = toRec2020(nits);
            const Rgb value = scrgbPixel(scrgb, x, y);
            for (std::size_t c = 0; c < 3; ++c) {
                worstPq = std::max(worstPq, std::abs(code.at(c) - pqEncode(rec2020.at(c))));
                double& worst = onRamp(x, y) ? worstImage : worstScrgb;
                worst = std::max(worst,
                                 std::abs(value.at(c) - (nits.at(c) / 80.0)) / (1.0 + brightest));
            }
        }
    }
    CHECK(worstPq <= 1);
    CHECK(worstScrgb <= 1e-3);
    CHECK(worstImage <= 3e-3);
    for (std::size_t c = 0; c < 3; ++c) {
        CHECK(pqDecode(displayCode(pq, 48, 6).at(c)) == doctest::Approx(kPaperWhite).epsilon(0.01));
        CHECK(scrgbAt(scrgb, 48, 6, c) * 80.0 == doctest::Approx(kPaperWhite).epsilon(0.01));
    }
}

TEST_CASE("UI quads: damage ignores unchanged middle draws without losing ordered changes") {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    constexpr platform::Extent kDamageExtent{3840, 2160};
    constexpr UiRect kNearA{10, 10, 20, 20};
    constexpr UiRect kNearB{20, 20, 20, 20};
    constexpr UiRect kFar{3500, 20, 200, 20};
    constexpr UiRect kInserted{17, 17, 20, 20};
    const auto checkArea = [&](rhi::RenderingArea expected) {
        const auto actual = batcher->damage(kDamageExtent);
        REQUIRE(actual.has_value());
        CHECK(actual->x == expected.x);
        CHECK(actual->y == expected.y);
        CHECK(actual->width == expected.width);
        CHECK(actual->height == expected.height);
    };
    const auto draw = [&](std::uint32_t color, bool insert, bool reorder) {
        batcher->clear();
        batcher->solid(reorder ? kNearB : kNearA, reorder ? 0x1234567FU : color);
        if (insert) {
            batcher->solid(kInserted, 0x00FF007FU);
        }
        batcher->solid(kFar, kWhite);
        batcher->solid(reorder ? kNearA : kNearB, reorder ? color : 0x1234567FU);
    };
    draw(0xFF00007FU, false, false);
    CHECK_FALSE(batcher->damage(kDamageExtent).has_value());
    draw(0x0000FF7FU, false, false);
    checkArea({10, 10, 20, 20});
    // Both outside draws change geometry and painter order; the far draw is unchanged.
    draw(0x0000FF7FU, false, true);
    checkArea({10, 10, 30, 30});
    checkArea({});
    draw(0x0000FF7FU, true, true);
    checkArea({17, 17, 20, 20});
    draw(0x0000FF7FU, false, true);
    checkArea({17, 17, 20, 20});
}

TEST_CASE("G-compose: held overlay damage preserves the full output") {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    renderer::FrameTarget target{.extent = {103, 101},
                                 .viewport = renderer::TargetRect{3, 2, kExtent},
                                 .readbacks = renderer::Readback::Display,
                                 .scene = renderer::SceneMode::RenderAndHold};
    (void)f.render({.view = renderer::DebugView::Solid}, target);

    target.scene = renderer::SceneMode::ShowHeld;
    target.overlay = overlayOf(*batcher);
    target.overlay->recordArea = [](void* context, rg::RenderGraph& graph, rg::TextureId image,
                                    platform::Extent extent, rhi::RenderingArea area) {
        return static_cast<QuadBatcher*>(context)->record(graph, image, extent, {.area = area});
    };
    const auto compare = [&] {
        target.overlayDamage = batcher->damage(target.extent);
        const auto partial = f.render({}, target);
        target.overlayDamage.reset();
        const auto full = f.render({}, target);
        CHECK(partial.display == full.display);
        return partial.display;
    };

    batcher->solid({0, 0, 103, 101}, 0x40608080U);
    batcher->rounded({95.25F, 93.25F, 10.0F, 10.0F}, 3.0F, 0xEEEE5570U);
    const auto first = compare();

    batcher->clear();
    batcher->solid({0, 0, 103, 101}, 0x40608080U);
    batcher->rounded({95.25F, 93.25F, 10.0F, 10.0F}, 3.0F, 0x55EEEE70U);
    const auto changed = compare();
    CHECK(first != changed);
    CHECK(compare() == changed);

    const auto drawOverlapping = [&](bool insert, bool reorder) {
        batcher->clear();
        constexpr UiRect kA{6, 6, 22, 22};
        constexpr UiRect kB{12, 12, 22, 22};
        batcher->solid(reorder ? kB : kA, reorder ? 0x0000FF80U : 0xFF000080U);
        if (insert) {
            batcher->rounded({9, 9, 24, 24}, 3.0F, 0x00FF0080U);
        }
        batcher->solid({96, 25, 6, 6}, kWhite);
        batcher->solid(reorder ? kA : kB, reorder ? 0xFF000080U : 0x0000FF80U);
    };
    drawOverlapping(false, false);
    const auto ordered = compare();
    drawOverlapping(false, true);
    const auto reordered = compare();
    CHECK(ordered != reordered);
    drawOverlapping(true, true);
    CHECK(compare() != reordered);
    drawOverlapping(false, true);
    CHECK(compare() == reordered);

    batcher->clear();
    CHECK(compare() != reordered);
    target.encoding = rhi::DisplayEncoding::Hdr10;
    CHECK(compare().size() == 103U * 101U);
    batcher->solid({70, 10, 6, 6}, kWhite);
    const auto beforePaperWhite = compare();
    target.paperWhiteNits = 400.0F;
    CHECK(compare() != beforePaperWhite);

    target.extent = {109, 107};
    CHECK(compare().size() == 109U * 107U);
}

TEST_CASE("UI quads: fractional edges, clips and rounded corners cover their exact area") {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    const auto area = [&] { return coveredArea(renderMenu(f, *batcher)); };

    batcher->clear();
    batcher->solid({10.25F, 20.5F, 30.5F, 0.4F}, kWhite); // Thinner than a pixel.
    batcher->solid({10.3F, 40.7F, 20.6F, 17.9F}, kWhite);
    batcher->solid({60.5F, 10.0F, 0.0F, 20.0F}, kWhite); // Empty: nothing shows.
    batcher->rounded({70.5F, 50.5F, 0.0F, 0.0F}, 4.0F, kWhite);
    CHECK(area() == doctest::Approx((30.5 * 0.4) + (20.6 * 17.9)).epsilon(1e-3));

    batcher->clear();
    batcher->setClip(UiRect{20.5F, 20.25F, 10.0F, 10.0F});
    batcher->solid({0.0F, 0.0F, 25.0F, 96.0F}, kWhite);
    batcher->solid({40.0F, 0.0F, 20.0F, 96.0F}, kWhite); // Outside the clip.
    batcher->setClip(std::nullopt);
    batcher->solid({80.0F, 80.0F, 4.0F, 4.0F}, kWhite);
    CHECK(area() == doctest::Approx((4.5 * 10.0) + 16.0).epsilon(1e-3));

    constexpr double kCorner = 4.0 - std::numbers::pi;
    batcher->clear();
    batcher->rounded({8.0F, 8.0F, 80.0F, 60.0F}, 16.0F, kWhite);
    const double outer = (80.0 * 60.0) - (kCorner * 16.0 * 16.0);
    CHECK(area() == doctest::Approx(outer).epsilon(2e-3));

    batcher->clear();
    batcher->rounded({8.0F, 8.0F, 80.0F, 60.0F}, 16.0F, kWhite, 3.0F);
    CHECK(area() ==
          doctest::Approx(outer - ((74.0 * 54.0) - (kCorner * 13.0 * 13.0))).epsilon(1e-2));
}

TEST_CASE("UI quads: shadows keep the area of their shape, lines have round ends, groups fade") {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    const auto render = [&] { return renderMenu(f, *batcher); };

    batcher->clear();
    batcher->shadow({28.0F, 30.0F, 40.0F, 36.0F}, 0.0F, 12.0F, kWhite);
    const auto shadow = render();
    CHECK(coveredArea(shadow) == doctest::Approx(40.0 * 36.0).epsilon(1e-2));
    CHECK(scrgbAt(shadow, 48, 48, 1) > 0.95);
    CHECK(scrgbAt(shadow, 27, 48, 1) == doctest::Approx(0.5).epsilon(0.1)); // On the edge.
    CHECK(scrgbAt(shadow, 12, 48, 1) < 0.01);

    batcher->clear();
    batcher->line(20.0F, 20.0F, 60.0F, 50.0F, 6.0F, kWhite);
    CHECK(coveredArea(render()) ==
          doctest::Approx((50.0 * 6.0) + (std::numbers::pi * 9.0)).epsilon(1e-2));

    batcher->clear();
    batcher->setGroup(10.0F, 0.5F);
    batcher->setClip(UiRect{0.0F, 0.0F, 96.0F, 30.0F}); // Moves with the group.
    batcher->solid({10.0F, 20.0F, 20.0F, 20.0F}, kWhite);
    batcher->setGroup(0.0F, 1.0F);
    batcher->setClip(std::nullopt);
    batcher->solid({60.0F, 20.0F, 10.0F, 10.0F}, kWhite);
    const auto group = render();
    CHECK(scrgbAt(group, 20, 25, 1) == 0.0);
    CHECK(scrgbAt(group, 20, 35, 1) == doctest::Approx(0.5).epsilon(0.01));
    CHECK(scrgbAt(group, 20, 45, 1) == 0.0);
    CHECK(coveredArea(group) == doctest::Approx((200.0 * 0.5) + 100.0).epsilon(0.01));
}

TEST_CASE("UI quads: thousands of quads draw in one pass and grow the frame buffer") {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    // Two layers of one-pixel quads: every black pixel is covered by the white one after it.
    batcher->clear();
    for (const std::uint32_t color : {0x000000FFU, kWhite}) {
        for (std::uint32_t y = 0; y < kExtent.height; ++y) {
            for (std::uint32_t x = 0; x < kExtent.width; ++x) {
                batcher->solid({static_cast<float>(x), static_cast<float>(y), 1.0F, 1.0F}, color);
            }
        }
    }
    CHECK(coveredArea(renderMenu(f, *batcher)) == doctest::Approx(96.0 * 96.0).epsilon(1e-6));
}

TEST_CASE("Menu-only frames show the overlay on black and restart the 3D history" *
          doctest::test_suite("gpu-smoke")) {
    const RendererFixture f;
    const auto batcher = makeBatcher(f);
    const renderer::MeshId quad = f.addMesh(makeQuad());
    const renderer::Placement place = placeAt({}, {8.0F, 8.0F, 1.0F});
    const renderer::CameraDesc camera = cameraAt({0.0, 0.0, 3.0});
    const auto draw = [&](const std::array<float, 3>& emission, bool scene3d, bool reset) {
        const std::array instances{renderer::InstanceDesc{
            .mesh = quad,
            .material =
                f.addMaterial({.baseColorFactor = {0.0F, 0.0F, 0.0F, 1.0F}, .emissive = emission}),
            .current = place,
            .previous = place}};
        unwrap(f.device->beginFrame(), "beginFrame");
        unwrap(f.renderer->renderFrame(
                   {.camera = camera,
                    .previousCamera = camera,
                    .instances = instances,
                    .directLighting = false,
                    .indirectLighting = false,
                    .accumulation = renderer::Accumulation::Converge,
                    .resetHistory = reset},
                   {.extent = kExtent,
                    .readbacks = renderer::Readback::Display,
                    .overlay = overlayOf(*batcher),
                    .scene = scene3d ? renderer::SceneMode::Render : renderer::SceneMode::None}),
               "renderFrame");
        return value(f.renderer->readback(), "readback");
    };
    // A menu can be the first thing the renderer draws.
    batcher->solid({0.0F, 0.0F, 48.0F, 96.0F}, kWhite);
    const auto menu = draw({}, false, false);
    CHECK((displayCode(menu, 20, 48) == std::array{255, 255, 255}));
    CHECK((displayCode(menu, 70, 48) == std::array{0, 0, 0}));

    batcher->clear();
    const auto red = displayCode(draw({1.0F, 0.0F, 0.0F}, true, true), 48, 48);
    const auto green = displayCode(draw({0.0F, 1.0F, 0.0F}, true, true), 48, 48);
    CHECK(red != green);
    (void)draw({1.0F, 0.0F, 0.0F}, true, true);
    // An overlay without quads leaves the menu frame black.
    CHECK((displayCode(draw({}, false, false), 48, 48) == std::array{0, 0, 0}));
    CHECK(displayCode(draw({0.0F, 1.0F, 0.0F}, true, false), 48, 48) == green);
}

TEST_CASE("Menu-only frames reject scene readbacks and unusable paper white") {
    const RendererFixture f;
    unwrap(f.device->beginFrame(), "beginFrame");
    CHECK_FALSE(f.renderer
                    ->renderFrame({}, {.extent = kExtent,
                                       .readbacks = renderer::Readback::Radiance,
                                       .scene = renderer::SceneMode::None})
                    .has_value());
    CHECK_FALSE(
        f.renderer
            ->renderFrame(
                {}, {.extent = kExtent, .paperWhiteNits = 0.0F, .scene = renderer::SceneMode::None})
            .has_value());
    CHECK_FALSE(f.renderer
                    ->renderFrame({}, {.extent = kExtent,
                                       .overlay = renderer::OverlayRecorder{},
                                       .scene = renderer::SceneMode::None})
                    .has_value());
}

} // namespace kagami::test
