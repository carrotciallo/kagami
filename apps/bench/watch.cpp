// SPDX-License-Identifier: Apache-2.0
#include "watch.hpp"

#include "frame_statistics.hpp"
#include "kit.hpp"
#include "stage.hpp"
#include "ui_overlay.hpp"

#include <kagami/platform/system.hpp>
#include <kagami/platform/window.hpp>

#include <algorithm>
#include <format>
#include <utility>
#include <variant>

namespace kagami::bench {
namespace {

using widgets::Kit;
namespace theme = widgets::theme;

constexpr std::uint32_t kNodes = 2048;
constexpr std::int64_t kMostTicks = 6; ///< Per frame; slower than that, time runs slower.
constexpr std::int64_t kSettle = 60;   ///< Ticks before the start that are shown.

/// The counters at the left edge.
class Counters {
public:
    explicit Counters(const app::UiOverlay& ui)
        : tree_(ui.fonts(), ui.chain(), kNodes, ui.numbers()),
          root_(Kit(tree_).add({}, {.id = "root"})),
          panel_(Kit(tree_).add(root_, {.id = "panel",
                                        .style = {.padding = 8, .gap = 6},
                                        .width = 400,
                                        .height = 640,
                                        .paint = {.fill = theme::kPanel}})),
          title_(Kit(tree_).text(panel_, "title", "")),
          speed_(Kit(tree_).number(panel_, "speed", "")),
          statistics_(tree_, panel_, "statistics", "Frame") {}

    void update(const Machine& machine, std::string title, platform::ResizeEvent viewport,
                float seconds) {
        const renderer::GpuStats stats = machine.renderer->stats();
        statistics_.push(seconds * 1e3F);
        mean_ += (seconds - mean_) / 16.0F;
        shown_ += seconds;
        if (shown_ > 0.25F) { // Faster, nobody can read it.
            shown_ = 0.0F;
            const auto span = machine.renderer->frameSpan();
            tree_.setText(title_, std::move(title));
            tree_.setText(speed_,
                          std::format("{:5.1f} fps  GPU {:5.2f} ms  {}x{}", 1.0F / mean_,
                                      span ? static_cast<double>(span->ticks) *
                                                 machine.device->timestampPeriod() * 1e-6
                                           : 0.0,
                                      stats.internalExtent.width, stats.internalExtent.height));
        }
        for (const render_2d::UiEvent& event : tree_.takeEvents()) {
            statistics_.handle(event);
        }
        statistics_.update(stats, machine.device->timestampPeriod(), seconds);
        tree_.advance(seconds);
        tree_.layout(viewport);
    }
    bool route(const platform::WindowEventPayload& event) { return tree_.route(event); }
    [[nodiscard]] const render_2d::UiTree& tree() const { return tree_; }

private:
    render_2d::UiTree tree_;
    render_2d::UiNodeId root_;
    render_2d::UiNodeId panel_;
    render_2d::UiNodeId title_;
    render_2d::UiNodeId speed_;
    app::FrameStatistics statistics_;
    float mean_ = 1.0F / 60.0F;
    float shown_ = 1.0F;
};

struct Keys {
    bool stopped = false; ///< The time of the game.
    bool counters = true;
    bool next = false;
    bool quit = false;
};

[[nodiscard]] Result<void> read(platform::Window& window, Counters& counters, Keys& keys) {
    std::vector<platform::WindowEvent> events;
    if (auto polled = window.pollEvents(events); !polled) {
        return polled;
    }
    for (const platform::WindowEvent& event : events) {
        keys.quit |= std::holds_alternative<platform::CloseRequestedEvent>(event.payload);
        const auto* key = std::get_if<platform::KeyEvent>(&event.payload);
        if (key == nullptr || !key->pressed) {
            counters.route(event.payload);
            continue;
        }
        keys.stopped = keys.stopped != (key->key == platform::KeyCode::Space);
        keys.counters = keys.counters != (key->key == platform::KeyCode::F3);
        keys.next |= key->key == platform::KeyCode::N;
        keys.quit |= key->key == platform::KeyCode::Escape;
    }
    return {};
}

/// What stays from test to test.
struct Show {
    platform::Window* window = nullptr;
    Machine* machine = nullptr;
    rhi::SwapchainHandle swapchain;
    app::UiOverlay* ui = nullptr;
    Counters* counters = nullptr;
    Keys keys;
};

/// Draws the state before the last step; nothing while the window has no size.
[[nodiscard]] Result<void> present(Show& show, Play& played, const Test& test, std::int64_t before,
                                   bool reset, float seconds) {
    rhi::Device& device = *show.machine->device;
    const platform::Extent extent = show.window->framebufferExtent();
    auto image = device.beginFrame().and_then(
        [&] { return device.acquireNextImage(show.swapchain, extent); });
    if (!image) {
        return std::unexpected(image.error());
    }
    if (!*image) {
        return {}; // Minimized, or on the way to another size.
    }
    const rhi::SwapchainInfo info = device.swapchainInfo(show.swapchain);
    const platform::DisplayColorInfo display = show.window->displayColorInfo();
    renderer::FrameTarget target{.swapchain = show.swapchain,
                                 .swapchainImage = (**image).texture,
                                 .extent = info.extent,
                                 .encoding = info.encoding,
                                 .displayTransform = renderer::drtPreset(
                                     info.encoding == rhi::DisplayEncoding::Sdr
                                         ? renderer::DrtPreset::Sdr
                                         : renderer::DrtPreset::Matched,
                                     renderer::DrtLook::Aces, display.peakNits, display.primaries)};
    show.counters->update(*show.machine, test.title,
                          {info.extent.width, info.extent.height, show.window->contentScale()},
                          seconds);
    if (show.keys.counters) {
        show.ui->draw(show.counters->tree());
        target.overlay = show.ui->recorder();
    }
    if (auto drawn = played.render(renderer::Accumulation::Temporal, reset, target, before);
        !drawn) {
        device.abandonAcquiredImage(show.swapchain);
        return drawn;
    }
    return device.present(show.swapchain);
}

/// Plays a test in real time, until its end or a key.
[[nodiscard]] Result<void> showTest(Show& show, const Test& test) {
    auto played = play(*show.machine, test);
    if (!played) {
        return std::unexpected(played.error());
    }
    if (auto done = played->skipTo(-kSettle); !done) {
        return done;
    }
    bool reset = true;
    std::uint64_t last = platform::monotonicNanoseconds();
    std::uint64_t left = 0; ///< Time that no tick has used.
    show.keys.next = false;
    while (played->tick < std::int64_t{test.ticks}) {
        if (auto done = read(*show.window, *show.counters, show.keys);
            !done || show.keys.quit || show.keys.next) {
            return done;
        }
        const std::uint64_t now = platform::monotonicNanoseconds();
        const std::uint64_t passed = now - std::exchange(last, now);
        left = std::min(left + passed, kMostTicks * kTickNs);
        const std::int64_t before = played->tick;
        for (; left >= kTickNs; left -= kTickNs) {
            if (auto done = show.keys.stopped ? Result<void>{} : played->step(); !done) {
                return done;
            }
        }
        if (auto done = present(show, *played, test, before, std::exchange(reset, false),
                                static_cast<float>(passed) * 1e-9F);
            !done) {
            return done;
        }
    }
    return {};
}

} // namespace

Result<void> watch(const Options& options, const Plan& plan) {
    auto window = platform::Window::create({.title = plan.title, .appId = "dev.kagami.bench"});
    if (!window) {
        return std::unexpected(window.error());
    }
    (*window)->setFullscreen(true);
    auto machine = openMachine(options, true);
    if (!machine) {
        return std::unexpected(machine.error());
    }
    rhi::Device& device = *(*machine)->device;
    auto swapchain = device.createSwapchain({.window = (*window)->nativeHandle(),
                                             .extent = (*window)->framebufferExtent(),
                                             .preferredEncoding = rhi::DisplayEncoding::Hdr10,
                                             .vsync = false,
                                             .debugName = "bench"});
    if (!swapchain) {
        return std::unexpected(swapchain.error());
    }
    auto ui = app::UiOverlay::create(*(*machine)->jobs, device, options.shaders, KAGAMI_TOOL_FONT,
                                     KAGAMI_NUMBER_FONT);
    if (!ui) {
        return std::unexpected(ui.error());
    }
    Counters counters(**ui);
    Show show{.window = window->get(),
              .machine = machine->get(),
              .swapchain = *swapchain,
              .ui = ui->get(),
              .counters = &counters,
              .keys = {}};
    for (const Test& test : plan.tests) {
        if (show.keys.quit ||
            (!options.only.empty() && !std::ranges::contains(options.only, test.name))) {
            continue;
        }
        if (auto done = showTest(show, test); !done) {
            return done;
        }
    }
    return device.waitIdle();
}

} // namespace kagami::bench
