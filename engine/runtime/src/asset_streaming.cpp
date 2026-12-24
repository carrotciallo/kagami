// SPDX-License-Identifier: Apache-2.0
// Streaming of cooked assets (docs/geometry.md §6.2-§6.4): material textures register their mip
// tail and meshes their coarse page, and the renderer's residency requests, single levels and fine
// pages, are read through platform::AsyncReader into the staging memory the renderer hands out.

#include "texture_format.hpp"

#include <kagami/core/log.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/cooked_assets.hpp>
#include <kagami/runtime/ktx2.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace kagami::runtime {
namespace {

[[nodiscard]] std::string describe(const renderer::ResidencyRequest& request) {
    if (const auto* page = std::get_if<renderer::MeshPage>(&request)) {
        return std::format("the fine page of mesh {}", page->mesh.index());
    }
    const auto& level = std::get<renderer::ImageMip>(request);
    return std::format("level {} of image {}", level.mip, level.image.index());
}

void closeFile(platform::AsyncReader& reader, platform::AsyncReader::File file) {
    const Result<void> closed = reader.close(file);
    KAGAMI_ASSERT(closed.has_value(), "a file open() returned closes");
}

} // namespace

Result<void> AssetLibrary::enableStreaming() {
    if (reader_) {
        return {};
    }
    auto reader = platform::AsyncReader::create();
    if (!reader) {
        return std::unexpected(reader.error());
    }
    reader_.emplace(*std::move(reader));
    return {};
}

Result<void> AssetLibrary::readNow(platform::AsyncReader& reader, platform::AsyncReader::File file,
                                   std::uint64_t offset, std::span<std::byte> destination) {
    auto request = reader.read(file, offset, destination);
    if (!request) {
        return std::unexpected(request.error());
    }
    // Only registration waits like this; stream() takes the other completions.
    for (std::size_t seen = completions_.size();; seen = completions_.size()) {
        reader.poll(completions_);
        const auto done = std::ranges::find(
            completions_.begin() + static_cast<std::ptrdiff_t>(seen), completions_.end(), *request,
            &platform::AsyncReader::Completion::request);
        if (done == completions_.end()) {
            std::this_thread::yield();
            continue;
        }
        const Result<std::size_t> bytes = done->bytes;
        completions_.erase(done);
        if (!bytes) {
            return std::unexpected(bytes.error());
        }
        if (*bytes != destination.size()) {
            return makeError(ErrorCode::Io, "short texture read");
        }
        return {};
    }
}

Result<renderer::ImageId> AssetLibrary::streamImage(renderer::Renderer& renderer,
                                                    platform::AsyncReader& reader,
                                                    const cooked::ManifestEntry& entry) {
    const std::string_view name = Manifest::nameOf(entry);
    const std::filesystem::path path = directory_ / Manifest::pathOf(entry);
    std::error_code error;
    if (entry.type != cooked::AssetType::Texture ||
        std::filesystem::file_size(path, error) != entry.size || error) {
        return makeError(ErrorCode::Io,
                         std::format("texture {} ({}) does not match its manifest entry",
                                     toString(entry.guid), name));
    }
    auto file = reader.open(path);
    if (!file) {
        return std::unexpected(file.error());
    }
    std::vector<std::byte> header(std::min<std::uint64_t>(kKtx2HeaderBytes, entry.size));
    auto layout = readNow(reader, *file, 0, header).and_then([&] {
        return readKtx2Layout(header, entry.size);
    });
    // docs/geometry.md §6.3: levels of 128 x 128 and smaller stay resident.
    const auto levels = layout ? static_cast<std::uint32_t>(layout->levels.size()) : 0U;
    std::uint32_t tail = 0;
    while (tail < levels && std::max(layout->width >> tail, layout->height >> tail) > 128) {
        ++tail;
    }
    std::vector<std::vector<std::byte>> mips;
    Result<void> read = layout.transform([](const Ktx2Layout&) {});
    for (std::uint32_t level = tail; read && level < levels; ++level) {
        const Ktx2Level& range = layout->levels[level];
        read = readNow(reader, *file, range.offset, mips.emplace_back(range.length));
    }
    closeFile(reader, *file);
    if (!read) {
        return std::unexpected(read.error());
    }
    auto id = renderer.addImage(renderer::ImageData{.width = layout->width,
                                                    .height = layout->height,
                                                    .format = formatOf(layout->format),
                                                    .mips = mips,
                                                    .name = name,
                                                    .mipLevels = levels});
    if (!id || tail == 0) {
        return id;
    }
    StreamedImage& streamed = streamed_[*id];
    streamed.file.path = path;
    for (const Ktx2Level& range : layout->levels) {
        streamed.offsets.push_back(range.offset);
    }
    return id;
}

Result<renderer::MeshId> AssetLibrary::streamMesh(renderer::Renderer& renderer,
                                                  const cooked::ManifestEntry& entry,
                                                  const CookedMesh& mesh) {
    const auto fine = [](const auto& all, std::uint32_t coarse) {
        return static_cast<std::uint32_t>(all.size()) - coarse;
    };
    const std::vector<gpu::ClusterLod> lods = clusterLods(mesh);
    std::vector<renderer::BlasLodData> blas = blasLods(mesh);
    blas.front().indices = {}; // LOD1 comes with the fine page
    auto id = renderer.addMesh(renderer::MeshData{
        .vertices = std::span(mesh.vertices).first(mesh.coarseVertexCount),
        .indices = {},
        .meshlets = mesh.meshlets.meshlets,
        .meshletVertices = std::span(mesh.meshlets.vertices).first(mesh.coarseMeshletVertexCount),
        .meshletTriangles =
            std::span(mesh.meshlets.triangles).first(mesh.coarseMeshletTriangleCount),
        .clusterLods = lods,
        .levelBegin = mesh.levelBegin,
        .blasLods = blas,
        .name = Manifest::nameOf(entry),
        .finePage = renderer::FinePage{
            .vertices = fine(mesh.vertices, mesh.coarseVertexCount),
            .meshletVertices = fine(mesh.meshlets.vertices, mesh.coarseMeshletVertexCount),
            .meshletTriangles = fine(mesh.meshlets.triangles, mesh.coarseMeshletTriangleCount),
            .indices = fine(mesh.indices, 0),
            .blasLod1Indices = mesh.blasLods.front().indexCount,
            .boundsMin = mesh.boundsMin,
            .boundsMax = mesh.boundsMax}});
    if (!id) {
        return id;
    }
    streamedMeshes_.emplace(*id,
                            StreamedMesh{.file = {.path = directory_ / Manifest::pathOf(entry)},
                                         .offset = mesh.finePageOffset});
    return id;
}

std::optional<AssetLibrary::FileRange>
AssetLibrary::rangeOf(const renderer::ResidencyRequest& request) {
    if (const auto* page = std::get_if<renderer::MeshPage>(&request)) {
        const auto mesh = streamedMeshes_.find(page->mesh);
        return mesh != streamedMeshes_.end()
                   ? std::optional(FileRange{&mesh->second.file, mesh->second.offset})
                   : std::nullopt;
    }
    const auto& level = std::get<renderer::ImageMip>(request);
    const auto image = streamed_.find(level.image);
    return image != streamed_.end()
               ? std::optional(FileRange{&image->second.file, image->second.offsets.at(level.mip)})
               : std::nullopt;
}

Result<void> AssetLibrary::stream(renderer::Renderer& renderer) {
    if (!reader_) {
        return {};
    }
    platform::AsyncReader& reader = *reader_;
    reader.poll(completions_);
    for (const platform::AsyncReader::Completion& completion : completions_) {
        const auto it = reads_.find(completion.request);
        KAGAMI_ASSERT(it != reads_.end(), "a completion of an unknown streaming read");
        const renderer::ResidencyRequest request = it->second;
        reads_.erase(it);
        const bool filled = completion.bytes && *completion.bytes == renderer::bytesOf(request);
        if (!filled) {
            // The renderer asks for it again.
            logWarn("asset streaming: reading {} failed: {}", describe(request),
                    completion.bytes ? std::string("short read")
                                     : completion.bytes.error().message);
        }
        renderer.commitResidency(request, filled);
    }
    completions_.clear();
    const std::span<const renderer::ResidencyRequest> wanted = renderer.residencyRequests();
    scratchRequests_.assign(wanted.begin(), wanted.end()); // stagingFor edits the list
    for (const renderer::ResidencyRequest& request : scratchRequests_) {
        const std::optional<FileRange> range = rangeOf(request);
        if (!range) {
            continue;
        }
        StreamedFile& source = *range->file;
        const auto file = reader.open(source.path);
        if (!file) {
            // The renderer keeps asking for it. A new cook deletes the artifacts it replaced, so
            // this lasts until the hot reload, or for good if that failed.
            if (!std::exchange(source.failed, true)) {
                logWarn("asset streaming: opening {} failed: {}", describe(request),
                        file.error().message);
            }
            continue;
        }
        source.failed = false;
        auto staging = renderer.stagingFor(request);
        if (!staging) {
            closeFile(reader, *file);
            if (staging.error().code == ErrorCode::OutOfMemory) {
                break; // throttled until the next frame
            }
            return std::unexpected(staging.error());
        }
        auto read = reader.read(*file, range->offset, *staging);
        closeFile(reader, *file); // An accepted read keeps the file alive.
        if (!read) {
            renderer.commitResidency(request, false);
            return std::unexpected(read.error());
        }
        reads_.emplace(*read, request);
    }
    return {};
}

} // namespace kagami::runtime
