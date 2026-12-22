// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/binary_io.hpp>
#include <kagami/physics/collider.hpp>
#include <kagami/runtime/cooked_collision.hpp>

#include <cmath>
#include <format>

namespace kagami::runtime {
namespace {

/// Reads the FileHeader of a file with `magic`.
[[nodiscard]] Result<void> readHeader(BinaryReader& in, std::uint32_t magic,
                                      std::string_view extension) {
    cooked::FileHeader file;
    cooked::read(in, file);
    if (!in.ok() || file.magic != magic || file.version != cooked::kSchemaVersion) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("not a .{} of this cooker version (re-cook the source)", extension));
    }
    return {};
}

} // namespace

std::vector<std::byte> writeCookedCollider(const CookedColliderFile& collider) {
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kColliderMagic,
                                          .version = cooked::kSchemaVersion});
    cooked::write(out, cooked::ColliderHeader{
                           .format = physics::colliderFormat(),
                           .materialCount = static_cast<std::uint32_t>(collider.materials.size())});
    for (const Guid& guid : collider.materials) {
        out.u64(guid.high);
        out.u64(guid.low);
    }
    out.bytes(collider.stream);
    return out.take();
}

Result<CookedColliderFile> readCookedCollider(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    if (auto header = readHeader(in, cooked::kColliderMagic, "kcol"); !header) {
        return std::unexpected(header.error());
    }
    cooked::ColliderHeader header;
    cooked::read(in, header);
    if (header.format != physics::colliderFormat()) {
        return makeError(ErrorCode::InvalidArgument,
                         "cooked for another version of the physics engine (re-cook the source)");
    }
    if (!in.ok() || header.materialCount > physics::kMaxColliderSlots) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kcol");
    }
    CookedColliderFile out;
    out.materials.resize(header.materialCount);
    for (Guid& guid : out.materials) {
        guid.high = in.u64();
        guid.low = in.u64();
    }
    const std::span<const std::byte> stream = in.bytes(in.remaining());
    if (!in.ok()) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kcol");
    }
    out.stream.assign(stream.begin(), stream.end());
    return out;
}

Result<void> validatePhysicsMaterial(const cooked::PhysicsMaterial& material) {
    if (!std::isfinite(material.friction) || material.friction < 0.0F ||
        !(material.restitution >= 0.0F) || !(material.restitution <= 1.0F) ||
        material.surface.back() != '\0') {
        return makeError(ErrorCode::InvalidArgument,
                         "a physics material needs friction >= 0, restitution in [0, 1] and a "
                         "surface name of at most 63 bytes");
    }
    return {};
}

std::vector<std::byte> writeCookedPhysicsMaterial(const cooked::PhysicsMaterial& material) {
    BinaryWriter out;
    cooked::write(out, cooked::FileHeader{.magic = cooked::kPhysicsMaterialMagic,
                                          .version = cooked::kSchemaVersion});
    cooked::write(out, material);
    return out.take();
}

Result<cooked::PhysicsMaterial> readCookedPhysicsMaterial(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    if (auto header = readHeader(in, cooked::kPhysicsMaterialMagic, "kphysmat"); !header) {
        return std::unexpected(header.error());
    }
    cooked::PhysicsMaterial material;
    cooked::read(in, material);
    if (!in.ok() || in.remaining() != 0) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kphysmat");
    }
    if (auto valid = validatePhysicsMaterial(material); !valid) {
        return std::unexpected(valid.error());
    }
    return material;
}

} // namespace kagami::runtime
