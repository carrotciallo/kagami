// SPDX-License-Identifier: Apache-2.0
#pragma once

// A cook output written without the cooker. Aborts when it cannot be written.

#include <kagami/core/assert.hpp>
#include <kagami/core/hash.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/manifest.hpp>
#include <kagami/runtime/simulation_library.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace kagami::test {

class CookOutput {
public:
    explicit CookOutput(std::filesystem::path directory) : directory_(std::move(directory)) {}

    /// The asset is named by its file, `<guid>.bin`.
    void add(const Guid& guid, runtime::cooked::AssetType type, std::span<const std::byte> bytes,
             std::span<const Guid> dependencies = {}) {
        const Hash128 hash = hash128(bytes);
        runtime::cooked::ManifestEntry entry{
            .guid = guid,
            .type = type,
            .dependencyOffset = static_cast<std::uint32_t>(manifest_.dependencies.size()),
            .contentHash = {hash.high, hash.low},
            .size = bytes.size()};
        entry.dependencyCount = static_cast<std::uint32_t>(dependencies.size());
        manifest_.dependencies.insert(manifest_.dependencies.end(), dependencies.begin(),
                                      dependencies.end());
        const std::string path = toString(guid) + ".bin";
        std::ranges::copy(path, entry.path.begin());
        std::ranges::copy(path, entry.name.begin());
        manifest_.entries.push_back(entry);
        write(path, bytes);
    }

    /// Writes the manifest, after the last add().
    void finish() {
        std::ranges::sort(manifest_.entries, {}, &runtime::cooked::ManifestEntry::guid);
        write("manifest.bin", runtime::writeManifest(manifest_));
    }

    /// Worlds keep a pointer to the library, so it gets a stable address.
    [[nodiscard]] std::unique_ptr<runtime::SimulationLibrary> open() const {
        auto library = runtime::SimulationLibrary::open(directory_);
        KAGAMI_ASSERT(library.has_value(), "fixture library does not open");
        return std::make_unique<runtime::SimulationLibrary>(std::move(*library));
    }

private:
    void write(const std::string& name, std::span<const std::byte> bytes) const {
        KAGAMI_ASSERT(platform::writeFileAtomic(directory_ / name, bytes).has_value(),
                      "fixture asset cannot be written");
    }

    std::filesystem::path directory_;
    runtime::Manifest manifest_;
};

} // namespace kagami::test
