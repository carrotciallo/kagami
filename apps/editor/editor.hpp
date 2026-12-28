// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "fly_camera.hpp"
#include "redraw.hpp"
#include "scene_file.hpp"
#include "shell.hpp"
#include "ui_overlay.hpp"

#include <kagami/core/jobs.hpp>
#include <kagami/platform/window.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/frame_builder.hpp>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace kagami::editor {

struct Editor {
    // The device builds its pipelines with the jobs, and its swapchain refers to the window.
    std::unique_ptr<JobSystem> jobs;
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::Device> device;
    std::unique_ptr<renderer::Renderer> renderer;
    runtime::AssetLibrary assets;
    std::unique_ptr<runtime::SimulationLibrary> library; ///< `world` points to it.
    SceneFile file;
    runtime::World world; ///< Follows the document of `file`.
    runtime::FrameBuilder builder;
    rhi::SwapchainHandle swapchain;
    std::unique_ptr<app::UiOverlay> ui;
    std::unique_ptr<Shell> shell;
    app::FlyCamera fly;
    Redraw redraw;
    std::filesystem::path panelFile; ///< Empty if there is no place for it.
    std::string savedPanels;
    float exposure = 0.0F; ///< Of the last frame, as the shell has it.
    std::uint64_t lastUpdate = 0;
    std::uint64_t lastDrawn = 0;
    std::optional<std::uint64_t> resized; ///< When the scene got its size, while it is coarse.
    bool pipelinesReady = false;
    bool focused = true;
    bool quit = false;
};

/// Does what the user asked the shell for.
void applyActions(Editor& e);
/// Closes the editor, after a question if something is not saved.
void quit(Editor& e);

} // namespace kagami::editor
