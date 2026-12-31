// SPDX-License-Identifier: Apache-2.0
#include "output.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/platform/system.hpp>

#include <algorithm>
#include <filesystem>
#include <format>
#include <string>
#include <system_error>
#include <utility>

namespace kagami::cooker {
namespace {

using runtime::cooked::AssetType;

[[nodiscard]] const char* extensionOf(AssetType type) {
    switch (type) {
    case AssetType::Mesh:
        return "kmesh";
    case AssetType::Texture:
        return "ktx2";
    case AssetType::Model:
        return "kmodel";
    case AssetType::Scene:
        return "kscene";
    case AssetType::LightProfile:
        return "kies";
    case AssetType::Collider:
        return "kcol";
    case AssetType::PhysicsMaterial:
        return "kphysmat";
    case AssetType::Animation:
        return "kanim";
    case AssetType::Sound:
        return "kaudio";
    case AssetType::Script:
        return "luau";
    case AssetType::MotionGraph:
        return "kgraph";
    case AssetType::Sequence:
        return "kseq";
    case AssetType::SoundCue:
        return "kcue";
    case AssetType::Music:
        return "kmusic";
    case AssetType::Font:
        return "font";
    case AssetType::FontSet:
        return "kfontset";
    case AssetType::UiDocument:
        return "kui";
    case AssetType::Environment:
        return "kenv";
    case AssetType::CameraTrack:
        return "ktrack";
    case AssetType::Material:
        return "kmat";
    case AssetType::NeuralTextureSet:
        return "ktsnc";
    }
    return "bin";
}

} // namespace

Result<void> Output::add(const Guid& guid, std::string_view subPath, AssetType type,
                         std::span<const std::byte> bytes, std::vector<Guid> dependencies) {
    const Hash128 hash = hash128(bytes);
    const std::string path = std::format("data/{}.{}", toHex(hash), extensionOf(type));
    runtime::cooked::ManifestEntry entry{
        .guid = guid, .type = type, .contentHash = {hash.high, hash.low}, .size = bytes.size()};
    std::ranges::copy(path, entry.path.begin());
    // Longer names are cut to fit; they serve humans and lookups by short stems.
    const std::string fullName =
        subPath.empty() ? std::string(name) : std::format("{}/{}", name, subPath);
    std::ranges::copy(std::string_view(fullName).substr(0, entry.name.size() - 1),
                      entry.name.begin());
    // Content-addressed: an existing file is reused only when it holds these bytes, so a
    // recook repairs a damaged artifact.
    const std::filesystem::path file = options->outDir / path;
    std::error_code error;
    const bool present = std::filesystem::exists(file, error);
    if (error) {
        return makeError(ErrorCode::Io,
                         std::format("cannot inspect {}: {}", file.string(), error.message()));
    }
    bool reusable = false;
    if (present) {
        const auto existing = platform::readFile(file);
        reusable = existing && std::ranges::equal(*existing, bytes);
    }
    if (!reusable) {
        if (auto written = platform::writeFileAtomic(file, bytes); !written) {
            return std::unexpected(written.error());
        }
        ++stats->written;
    }
    record.entries.push_back(entry);
    record.dependencies.push_back(std::move(dependencies));
    return {};
}

Result<void> writeIfChanged(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    const auto previous = platform::readFile(path);
    if (previous && std::ranges::equal(*previous, bytes)) {
        return {};
    }
    return platform::writeFileAtomic(path, bytes);
}

} // namespace kagami::cooker
