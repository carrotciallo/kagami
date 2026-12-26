// SPDX-License-Identifier: Apache-2.0
// Read-only surface feedback; the Vulkan WSI owns the surface image description.
#include "linux/wayland_helpers.hpp"

#include <color-management-v1-client-protocol.h>
#include <unistd.h>
#include <wayland-client.h>

#include <algorithm>

namespace kagami::platform::detail {

void WaylandWindow::bindColorManager(wl_registry* registry, std::uint32_t name,
                                     std::uint32_t version) {
    colorManager_ = static_cast<wp_color_manager_v1*>(
        wl_registry_bind(registry, name, &wp_color_manager_v1_interface, std::min(version, 2U)));
    static constexpr wp_color_manager_v1_listener kListener{
        .supported_intent = [](void*, wp_color_manager_v1*, std::uint32_t) {},
        .supported_feature =
            [](void* data, wp_color_manager_v1*, std::uint32_t feature) {
                if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC) {
                    self(data)->colorParametric_ = true;
                }
            },
        .supported_tf_named = [](void*, wp_color_manager_v1*, std::uint32_t) {},
        .supported_primaries_named = [](void*, wp_color_manager_v1*, std::uint32_t) {},
        .done = [](void*, wp_color_manager_v1*) {},
    };
    wp_color_manager_v1_add_listener(colorManager_, &kListener, this);
}

void WaylandWindow::createColorFeedback() {
    if (colorManager_ == nullptr) {
        return;
    }
    colorFeedback_ = wp_color_manager_v1_get_surface_feedback(colorManager_, surface_);
    static constexpr wp_color_management_surface_feedback_v1_listener kListener{
        .preferred_changed = [](void* data, wp_color_management_surface_feedback_v1*,
                                std::uint32_t) { self(data)->queryDisplayColor(); },
        .preferred_changed2 = [](void* data, wp_color_management_surface_feedback_v1*,
                                 std::uint32_t, std::uint32_t) { self(data)->queryDisplayColor(); },
    };
    wp_color_management_surface_feedback_v1_add_listener(colorFeedback_, &kListener, this);
    queryDisplayColor();
}

void WaylandWindow::queryDisplayColor() {
    destroyColorQuery();
    pendingColor_ = {};
    targetPeak_ = targetMaxCll_ = encodingPeak_ = 0;
    targetMinimum_.reset();
    colorIcc_ = colorPq_ = false;
    colorDescription_ =
        colorParametric_
            ? wp_color_management_surface_feedback_v1_get_preferred_parametric(colorFeedback_)
            : wp_color_management_surface_feedback_v1_get_preferred(colorFeedback_);
    static constexpr wp_image_description_v1_listener kListener{
        .failed = [](void* data, wp_image_description_v1*, std::uint32_t,
                     const char*) { self(data)->destroyColorQuery(); },
        .ready = [](void* data, wp_image_description_v1* description,
                    std::uint32_t) { self(data)->readDisplayColor(description); },
        .ready2 = [](void* data, wp_image_description_v1* description, std::uint32_t,
                     std::uint32_t) { self(data)->readDisplayColor(description); },
    };
    wp_image_description_v1_add_listener(colorDescription_, &kListener, this);
}

void WaylandWindow::readDisplayColor(wp_image_description_v1* description) {
    // The compositor has delivered ready/ready2: get_information is now legal.
    colorInformation_ = wp_image_description_v1_get_information(description);
    static constexpr wp_image_description_info_v1_listener kListener{
        .done =
            [](void* data, wp_image_description_info_v1* information) {
                auto* window = self(data);
                wp_image_description_info_v1_destroy(information);
                window->colorInformation_ = nullptr;
                if (!window->colorIcc_) {
                    auto& color = window->pendingColor_;
                    if (window->targetMinimum_) {
                        color.minNits = static_cast<double>(*window->targetMinimum_) / 10000.0;
                    }
                    const auto target =
                        window->targetMaxCll_ > 0 ? window->targetMaxCll_ : window->targetPeak_;
                    if (target > 0) {
                        color.peakNits = target;
                        color.source = DisplayColorSource::Wayland;
                    } else if (!window->colorPq_ && window->encodingPeak_ > 0) {
                        color.peakNits = window->encodingPeak_;
                        color.source = DisplayColorSource::Wayland;
                    }
                } else {
                    window->pendingColor_ = {};
                }
                window->finishDisplayColor();
            },
        .icc_file =
            [](void* data, wp_image_description_info_v1*, int fd, std::uint32_t) {
                close(fd);
                self(data)->colorIcc_ = true;
            },
        .primaries = [](void*, wp_image_description_info_v1*, std::int32_t, std::int32_t,
                        std::int32_t, std::int32_t, std::int32_t, std::int32_t, std::int32_t,
                        std::int32_t) {},
        .primaries_named = [](void*, wp_image_description_info_v1*, std::uint32_t) {},
        .tf_power = [](void*, wp_image_description_info_v1*, std::uint32_t) {},
        .tf_named =
            [](void* data, wp_image_description_info_v1*, std::uint32_t tf) {
                self(data)->colorPq_ = tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ;
            },
        .luminances =
            [](void* data, wp_image_description_info_v1*, std::uint32_t minimum,
               std::uint32_t maximum, std::uint32_t reference) {
                auto* window = self(data);
                window->encodingPeak_ = maximum;
                window->pendingColor_.minNits = static_cast<double>(minimum) / 10000.0;
                window->pendingColor_.referenceNits = reference;
            },
        .target_primaries =
            [](void* data, wp_image_description_info_v1*, std::int32_t rx, std::int32_t ry,
               std::int32_t gx, std::int32_t gy, std::int32_t bx, std::int32_t by, std::int32_t wx,
               std::int32_t wy) {
                self(data)->pendingColor_.primaries =
                    color::RgbColorSpace{{rx / 1'000'000.0, ry / 1'000'000.0},
                                         {gx / 1'000'000.0, gy / 1'000'000.0},
                                         {bx / 1'000'000.0, by / 1'000'000.0},
                                         {wx / 1'000'000.0, wy / 1'000'000.0}};
            },
        .target_luminance =
            [](void* data, wp_image_description_info_v1*, std::uint32_t minimum,
               std::uint32_t maximum) {
                self(data)->targetPeak_ = maximum;
                self(data)->targetMinimum_ = minimum;
            },
        .target_max_cll = [](void* data, wp_image_description_info_v1*,
                             std::uint32_t maximum) { self(data)->targetMaxCll_ = maximum; },
        .target_max_fall = [](void*, wp_image_description_info_v1*, std::uint32_t) {},
    };
    wp_image_description_info_v1_add_listener(colorInformation_, &kListener, this);
}

void WaylandWindow::finishDisplayColor() {
    const bool changed = pendingColor_ != displayColor_;
    displayColor_ = pendingColor_;
    destroyColorQuery();
    if (changed) {
        push(DisplayColorChanged{});
    }
}

void WaylandWindow::destroyColorQuery() noexcept {
    destroyIf(colorInformation_, wp_image_description_info_v1_destroy);
    destroyIf(colorDescription_, wp_image_description_v1_destroy);
}

void WaylandWindow::destroyDisplayColor() noexcept {
    destroyColorQuery();
    destroyIf(colorFeedback_, wp_color_management_surface_feedback_v1_destroy);
    destroyIf(colorManager_, wp_color_manager_v1_destroy);
}

} // namespace kagami::platform::detail
