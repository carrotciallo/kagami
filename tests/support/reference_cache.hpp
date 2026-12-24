// SPDX-License-Identifier: Apache-2.0
// Disk cache for the Converge references of the image-quality gates. A reference is a function of
// the engine code (static libraries and compiled shaders), the test sources that build the scene,
// the frame parameters and the driver; all of them key the cached readback, so any change renders
// it again. The cache lives in the build tree (KAGAMI_REFERENCE_CACHE_DIR); deleting that
// directory forces fresh references.
#pragma once

#include "gpu_test_support.hpp"

#include <kagami/core/hash.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/rhi/device.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace kagami::test {
namespace reference_cache {

class Key {
public:
    template <typename T>
        requires std::is_arithmetic_v<T> || std::is_enum_v<T>
    void add(T value) {
        std::array<char, sizeof(T)> bytes{};
        std::memcpy(bytes.data(), &value, sizeof(T));
        bytes_.append(bytes.data(), bytes.size());
    }
    void add(std::string_view text) {
        add(text.size());
        bytes_.append(text);
    }
    void addFile(const std::filesystem::path& path) {
        std::ifstream file(path, std::ios::binary);
        REQUIRE_MESSAGE(file.good(), "reference cache input missing: " << path.string());
        add(path.generic_string());
        add(std::string_view(std::string(std::istreambuf_iterator<char>(file), {})));
    }
    /// A file, or every regular file below a directory in path order.
    void addInput(const std::filesystem::path& path, bool headersOnly = false) {
        if (!std::filesystem::is_directory(path)) {
            addFile(path);
            return;
        }
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(path)) {
            if (entry.is_regular_file() && (!headersOnly || entry.path().extension() == ".hpp")) {
                files.push_back(entry.path());
            }
        }
        std::ranges::sort(files);
        for (const auto& file : files) {
            addFile(file);
        }
    }
    void add(const Vec3d& v) {
        add(v.x);
        add(v.y);
        add(v.z);
    }
    void add(const Vec3& v) {
        add(v.x);
        add(v.y);
        add(v.z);
    }
    void add(const Quat& q) {
        add(q.x);
        add(q.y);
        add(q.z);
        add(q.w);
    }
    template <typename Tag>
    void add(Handle<Tag> handle) {
        add(handle.packed());
    }
    template <typename T, std::size_t N>
    void add(const std::array<T, N>& values) {
        for (const T& v : values) {
            add(v);
        }
    }
    void add(const renderer::Placement& p) {
        add(p.position);
        add(p.rotation);
        add(p.scale);
    }
    void add(const renderer::CameraDesc& c) {
        add(c.position);
        add(c.rotation);
        add(c.verticalFov);
        add(c.nearPlane);
        add(c.ev100);
        add(c.exposure);
        add(c.focalLength);
        add(c.fNumber);
        add(c.focusDistance);
        add(c.shutterAngle);
        add(c.bladeCount);
        add(c.tiltShift);
    }
    void add(const renderer::InstanceDesc& i) {
        add(i.mesh);
        add(i.material);
        add(i.entity);
        add(i.current);
        add(i.previous);
        add(i.lightProxy);
        add(i.pose);
    }
    void add(const renderer::PoseDesc& p) {
        for (const std::span<const gpu::Float3x4> palette : {p.current, p.previous}) {
            add(std::string_view(toHex(hash128(std::as_bytes(palette)))));
        }
        add(p.headUp);
        add(p.headForward);
    }
    void add(const renderer::LightDesc& l) {
        add(l.type);
        add(l.placement);
        add(l.intensity);
        add(l.color);
        add(l.innerConeAngle);
        add(l.outerConeAngle);
        add(l.size);
        add(l.radius);
        add(l.profile);
        add(l.profileSolidAngle);
        add(l.gobo);
        add(l.angularRadius);
        add(l.sun);
        add(l.toonKey);
    }

    [[nodiscard]] std::string hex() const {
        return toHex(hash128(std::as_bytes(std::span(bytes_.data(), bytes_.size()))));
    }

private:
    std::string bytes_;
};

/// Hash of the engine inputs: KAGAMI_REFERENCE_CACHE_INPUTS lists libraries and directories
/// (shaders, cooked assets), separated by '|'. Computed once per process.
inline const std::string& engineInputs() {
    static const std::string hex = [] {
        Key key;
        std::string_view inputs = KAGAMI_REFERENCE_CACHE_INPUTS;
        while (!inputs.empty()) {
            const std::size_t end = std::min(inputs.find('|'), inputs.size());
            key.addInput(std::filesystem::path(inputs.substr(0, end)));
            inputs.remove_prefix(std::min(end + 1, inputs.size()));
        }
        const auto support =
            std::filesystem::path(std::source_location::current().file_name()).parent_path();
        key.addInput(support);
        for (const auto* directory : {"renderer", "runtime", "tools"}) {
            key.addInput(support.parent_path() / directory, true);
        }
        return key.hex();
    }();
    return hex;
}

template <typename T>
void append(std::string& out, const T* data, std::size_t count) {
    const std::size_t at = out.size();
    out.resize(at + (count * sizeof(T)));
    if (count == 0) {
        return;
    }
    std::memcpy(&out[at], data, count * sizeof(T));
}

/// Copies `count` values out of `in` at `at`; false when `in` is too short.
template <typename T>
bool take(std::string_view in, std::size_t& at, T* data, std::size_t count) {
    if (in.size() - at < count * sizeof(T)) {
        return false;
    }
    if (count == 0) {
        return true;
    }
    std::memcpy(data, &in[at], count * sizeof(T));
    at += count * sizeof(T);
    return true;
}

template <typename T>
bool takeVector(std::string_view in, std::size_t& at, std::vector<T>& out) {
    std::uint64_t count = 0;
    if (!take(in, at, &count, 1) || count > in.size() / sizeof(T)) {
        return false;
    }
    out.resize(count);
    return take(in, at, out.data(), out.size());
}

inline std::optional<renderer::FrameReadback> load(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file.good()) {
        return std::nullopt;
    }
    const std::string bytes(std::istreambuf_iterator<char>(file), {});
    renderer::FrameReadback r;
    std::size_t at = 0;
    if (!take(bytes, at, &r.width, 1) || !take(bytes, at, &r.height, 1) ||
        !take(bytes, at, &r.encoding, 1) || !takeVector(bytes, at, r.radiance) ||
        !takeVector(bytes, at, r.display) || at != bytes.size()) {
        return std::nullopt;
    }
    return r;
}

inline void store(const std::filesystem::path& path, const renderer::FrameReadback& r) {
    std::string bytes;
    append(bytes, &r.width, 1);
    append(bytes, &r.height, 1);
    append(bytes, &r.encoding, 1);
    const std::uint64_t radianceCount = r.radiance.size();
    append(bytes, &radianceCount, 1);
    append(bytes, r.radiance.data(), r.radiance.size());
    const std::uint64_t displayCount = r.display.size();
    append(bytes, &displayCount, 1);
    append(bytes, r.display.data(), r.display.size());

    std::filesystem::create_directories(path.parent_path());
    const std::filesystem::path partial = path.string() + ".partial";
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        REQUIRE_MESSAGE(file.good(), "writing " << partial.string());
    }
    std::filesystem::rename(partial, path); // Atomic: a parallel reader sees all or nothing.
}

/// Serialize values, not storage addresses or struct padding. The Converge gate sets
/// accumulation, history reset, frame index and readbacks; the Temporal-only settings are ignored.
inline void addFrame(Key& key, const renderer::FrameDesc& frame,
                     const renderer::FrameTarget& target, std::string_view sceneContent) {
    key.add(sceneContent);
    key.add(target.extent.width);
    key.add(target.extent.height);
    key.add(target.encoding);
    key.add(target.testPattern);
    key.add(target.scene3d);
    const renderer::DisplayTransform transform =
        target.displayTransform.value_or(renderer::drtPreset(
            target.encoding == rhi::DisplayEncoding::Sdr ? renderer::DrtPreset::Sdr
                                                         : renderer::DrtPreset::Hdr1000Rec2020,
            renderer::DrtLook::Aces, 0.0, {}));
    key.add(transform.peakNits);
    key.add(transform.look);
    for (const auto& c : {transform.limiting.red, transform.limiting.green, transform.limiting.blue,
                          transform.limiting.white}) {
        key.add(c.x);
        key.add(c.y);
    }
    key.add(frame.camera);
    key.add(frame.previousCamera);
    key.add(frame.instances.size());
    for (const renderer::InstanceDesc& i : frame.instances) {
        key.add(i);
    }
    key.add(frame.poses.size());
    for (const renderer::PoseDesc& p : frame.poses) {
        key.add(p);
    }
    key.add(frame.lights.size());
    for (const renderer::LightDesc& l : frame.lights) {
        key.add(l);
    }
    key.add(frame.environment.mode);
    key.add(frame.environment.radiance);
    key.add(frame.directLighting);
    key.add(frame.indirectLighting);
    key.add(frame.view);

    key.add(frame.fog.density);
    key.add(frame.fog.heightFalloff);
    key.add(frame.fog.albedo);
    key.add(frame.fog.g);
    key.add(frame.decals.size());
    for (const renderer::DecalDesc& decal : frame.decals) {
        key.add(decal.placement);
        key.add(decal.material);
        key.add(decal.angleFade);
    }
    key.add(frame.bloom);
    key.add(frame.flare);
    key.add(frame.vignette);
    key.add(frame.glare);
    if (frame.camera.exposure == renderer::ExposureMode::Auto) {
        key.add(frame.deltaSeconds);
    }
}

inline renderer::FrameReadback get(const std::filesystem::path& path, const auto& render) {
    if (auto cached = load(path)) {
        return *std::move(cached);
    }
    renderer::FrameReadback result = render();
    store(path, result);
    return result;
}

} // namespace reference_cache

/// Identity of mesh/material/image data not already fixed by hashed fixture sources and cooked
/// inputs. Callers must hash any varying resource content, even when the renderer handles match.
struct ReferenceScene {
    std::string_view content;
};
/// Only for deterministic resources completely defined by the hashed sources and disk inputs.
inline constexpr ReferenceScene kSourceBackedReference{};

/// Returns a cached Converge readback when the scene, engine, caller, frame and driver match.
inline renderer::FrameReadback cachedReference(ReferenceScene scene, const rhi::Device& device,
                                               const renderer::FrameDesc& frame,
                                               const renderer::FrameTarget& target,
                                               std::uint32_t frames, std::source_location where,
                                               const auto& render) {
    // Overlay callbacks cannot be fingerprinted from the target descriptor.
    if (target.overlay) {
        return render();
    }
    reference_cache::Key key;
    key.add(std::string_view(reference_cache::engineInputs()));
    key.addFile(where.file_name());
    key.add(where.line());
    key.add(std::string_view(device.adapter().name));
    key.add(std::string_view(device.adapter().driverInfo));
    key.add(device.adapter().apiVersion);
    key.add(frames);
    reference_cache::addFrame(key, frame, target, scene.content);
    return reference_cache::get(
        std::filesystem::path(KAGAMI_REFERENCE_CACHE_DIR) / (key.hex() + ".bin"), render);
}

} // namespace kagami::test
