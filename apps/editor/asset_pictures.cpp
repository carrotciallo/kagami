// SPDX-License-Identifier: Apache-2.0
// The picture of the selected asset: read from the cache of the user, or rendered once.
#include "asset_browser.hpp"
#include "editor.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <algorithm>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::editor {
namespace {

constexpr std::string_view kImage = "asset-picture";

[[nodiscard]] rhi::Format formatOf(runtime::TextureFormat format) {
    switch (format) {
    case runtime::TextureFormat::Bc7Unorm:
        return rhi::Format::Bc7Unorm;
    case runtime::TextureFormat::Bc7Srgb:
        return rhi::Format::Bc7Srgb;
    case runtime::TextureFormat::Bc6hUfloat:
        return rhi::Format::Bc6hUfloat;
    }
    std::unreachable();
}

void show(Editor& e, const render_2d::UiImageData& data) {
    if (auto added = e.ui->images().add(kImage, data); !added) {
        logWarn("editor: {}", added.error().message);
        return;
    }
    e.shell->showPicture(std::string(kImage));
}

/// `texels` is a Previewer::Picture as bytes.
void showRendered(Editor& e, std::vector<std::byte> texels) {
    const std::vector<std::vector<std::byte>> mips{std::move(texels)};
    show(e, {.width = Previewer::kPixels,
             .height = Previewer::kPixels,
             .format = rhi::Format::Rgba8Srgb,
             .mips = mips});
}

/// The levels of a texture that are not larger than the picture by far.
void showTexture(Editor& e, const Guid& texture) {
    auto image =
        e.assets.read(texture, runtime::cooked::AssetType::Texture)
            .and_then([](const std::vector<std::byte>& file) { return runtime::readKtx2(file); });
    if (!image) {
        logWarn("editor: {}", image.error().message);
        return;
    }
    constexpr std::uint32_t kLargest = 2 * Previewer::kPixels;
    std::size_t first = 0;
    while (first + 1 < image->levels.size() &&
           std::max(image->width, image->height) >> first > kLargest) {
        ++first;
    }
    show(e, {.width = std::max(image->width >> first, 1U),
             .height = std::max(image->height >> first, 1U),
             .format = formatOf(image->format),
             .mips = std::span(image->levels).subspan(first)});
}

[[nodiscard]] std::filesystem::path fileOf(const Editor& e) {
    return thumbnailCachePath(e.user.cache / "pictures", e.pictured.asset,
                              e.pictured.content.value_or(Hash128{}));
}

/// Another asset is selected, or it was cooked again.
void changePicture(Editor& e, const SourceAsset* asset) {
    if (e.previewer) {
        e.previewer->stop();
    }
    e.pictureMissing = false;
    if (asset == nullptr || !e.pictured.content) {
        e.shell->showPicture("");
        return;
    }
    if (asset->kind == "texture") {
        showTexture(e, asset->guid);
        return;
    }
    if (asset->kind != "model" && asset->kind != "procmesh" && asset->kind != "material") {
        e.shell->showPicture("");
        return;
    }
    const std::filesystem::path file = fileOf(e);
    std::error_code error;
    if (!e.pictured.edited && std::filesystem::exists(file, error)) {
        auto texels = platform::readFile(file);
        if (texels && texels->size() == std::size_t{Previewer::kPixels} * Previewer::kPixels * 4) {
            showRendered(e, std::move(*texels));
            return;
        }
    }
    e.pictureMissing = true;
}

[[nodiscard]] Result<void> render(Editor& e, const SourceAsset& asset) {
    if (!e.previewer) {
        auto previewer = Previewer::create(*e.device, e.options.shaders, e.workspace->cooked());
        if (!previewer) {
            return std::unexpected(previewer.error());
        }
        e.previewer = std::move(*previewer);
    }
    if (!e.previewer->busy()) {
        const SourceDocument* open = e.documents.shown();
        std::optional<runtime::CookedMaterial> edited;
        if (e.pictured.edited && open != nullptr) {
            const auto material = parseMaterial(open->document().text());
            if (!material) { // The document tells why.
                e.pictureMissing = false;
                return {};
            }
            edited = *material;
        }
        if (auto started = e.previewer->start(asset.guid, asset.kind == "material", edited);
            !started) {
            return started;
        }
    }
    const auto picture = e.previewer->advance();
    if (!picture) {
        return std::unexpected(picture.error());
    }
    if (!*picture) {
        return {};
    }
    const auto bytes = std::as_bytes(std::span(**picture));
    std::vector<std::byte> texels(bytes.begin(), bytes.end());
    if (!e.pictured.edited) {
        const std::filesystem::path file = fileOf(e);
        std::error_code error;
        std::filesystem::create_directories(file.parent_path(), error);
        if (const auto kept = platform::writeFileAtomic(file, texels); !kept) {
            logWarn("editor: {}", kept.error().message); // It is rendered again next time.
        }
    }
    e.pictureMissing = false;
    showRendered(e, std::move(texels));
    return {};
}

/// The asset of the document that the user edits, or else the selected one; null: none.
[[nodiscard]] const SourceAsset* shownAsset(const Editor& e, const SourceDocument* open) {
    if (!e.workspace) {
        return nullptr;
    }
    if (open != nullptr) {
        return e.workspace->find(open->asset());
    }
    return e.shell->panelShown("assets") ? e.shell->assets().selected() : nullptr;
}

} // namespace

void followPicture(Editor& e, bool idle) {
    const SourceDocument* open = e.shell->panelShown("document") ? e.documents.shown() : nullptr;
    const SourceAsset* asset = shownAsset(e, open);
    Editor::Pictured now;
    if (asset != nullptr) {
        now = {.asset = asset->guid, .content = e.assets.assetHash(asset->guid)};
        if (open != nullptr && open->kind() == "material" && open->document().modified() &&
            open->document().problem().empty()) {
            now.edited = hash128(std::as_bytes(std::span(open->document().text())));
        }
    }
    if (now != e.pictured) {
        e.pictured = now;
        changePicture(e, asset);
    }
    if (!idle || !e.pictureMissing || asset == nullptr) {
        return;
    }
    if (const auto rendered = render(e, *asset); !rendered) {
        e.pictureMissing = false;
        refuse(e, rendered.error());
    }
}

} // namespace kagami::editor
