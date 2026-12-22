// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/binary_io.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/manifest.hpp>

#include <algorithm>
#include <filesystem>
#include <format>

namespace kagami::runtime {

const cooked::ManifestEntry* Manifest::find(const Guid& guid) const noexcept {
    const auto it = std::ranges::lower_bound(entries, guid, {}, &cooked::ManifestEntry::guid);
    return it != entries.end() && it->guid == guid ? &*it : nullptr;
}

std::span<const Guid> Manifest::dependenciesOf(const cooked::ManifestEntry& entry) const {
    return std::span(dependencies).subspan(entry.dependencyOffset, entry.dependencyCount);
}

const cooked::ManifestEntry* Manifest::findByName(std::string_view name) const noexcept {
    const auto it = std::ranges::find(entries, name, &Manifest::nameOf);
    return it != entries.end() ? &*it : nullptr;
}

std::string_view Manifest::pathOf(const cooked::ManifestEntry& entry) noexcept {
    const std::string_view path(entry.path.data(), entry.path.size());
    return path.substr(0, path.find('\0'));
}

std::string_view Manifest::nameOf(const cooked::ManifestEntry& entry) noexcept {
    const std::string_view name(entry.name.data(), entry.name.size());
    return name.substr(0, name.find('\0'));
}

Hash128 Manifest::hashOf(const cooked::ManifestEntry& entry) noexcept {
    return {.high = entry.contentHash[0], .low = entry.contentHash[1]};
}

std::vector<std::byte> writeManifest(const Manifest& manifest) {
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kManifestMagic,
                                          .version = cooked::kSchemaVersion});
    out.u32(static_cast<std::uint32_t>(manifest.entries.size()));
    out.u32(static_cast<std::uint32_t>(manifest.dependencies.size()));
    for (const cooked::ManifestEntry& entry : manifest.entries) {
        cooked::write(out, entry);
    }
    for (const Guid& guid : manifest.dependencies) {
        out.u64(guid.high);
        out.u64(guid.low);
    }
    return out.take();
}

Result<Manifest> readManifest(std::span<const std::byte> bytes) {
    const auto corrupt = [] { return makeError(ErrorCode::InvalidArgument, "corrupt manifest"); };
    BinaryReader in(bytes);
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != cooked::kManifestMagic ||
        file.version != cooked::kSchemaVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a manifest of this cooker version (re-cook the sources)");
    }
    const std::uint32_t entryCount = in.u32();
    const std::uint32_t dependencyCount = in.u32();
    if (!in.ok() ||
        entryCount >
            in.remaining() / reflect::serializedSize(cooked::reflection::kManifestEntryInfo) ||
        dependencyCount > in.remaining() / 16) {
        return corrupt();
    }
    Manifest manifest;
    manifest.entries.resize(entryCount);
    for (cooked::ManifestEntry& entry : manifest.entries) {
        cooked::read(in, entry);
    }
    manifest.dependencies.resize(dependencyCount);
    for (Guid& guid : manifest.dependencies) {
        guid.high = in.u64();
        guid.low = in.u64();
    }
    if (!in.ok() || in.remaining() != 0) {
        return corrupt();
    }
    for (std::size_t i = 0; i < manifest.entries.size(); ++i) {
        const cooked::ManifestEntry& entry = manifest.entries[i];
        const std::string_view path = Manifest::pathOf(entry);
        const bool ordered = i == 0 || manifest.entries[i - 1].guid < entry.guid;
        const bool depsInRange =
            std::size_t{entry.dependencyOffset} + entry.dependencyCount <= dependencyCount;
        const std::filesystem::path relative(path);
        const bool pathSafe = !path.empty() && !relative.has_root_path() && !path.contains("..") &&
                              !path.contains('\\') && !path.contains(':');
        if (entry.guid.isNull() || !ordered || !depsInRange || !pathSafe) {
            return corrupt();
        }
    }
    return manifest;
}

Result<std::vector<std::byte>> readArtifact(const std::filesystem::path& directory,
                                            const cooked::ManifestEntry& entry,
                                            cooked::AssetType type) {
    const std::string_view name = Manifest::nameOf(entry);
    if (entry.type != type) {
        return makeError(ErrorCode::InvalidArgument, std::format("asset {} ({}) has the wrong type",
                                                                 toString(entry.guid), name));
    }
    auto bytes = platform::readFile(directory / Manifest::pathOf(entry));
    if (!bytes) {
        return std::unexpected(bytes.error());
    }
    if (bytes->size() != entry.size || hash128(*bytes) != Manifest::hashOf(entry)) {
        return makeError(ErrorCode::Io,
                         std::format("asset {} ({}) does not match its manifest hash",
                                     toString(entry.guid), name));
    }
    return bytes;
}

} // namespace kagami::runtime
