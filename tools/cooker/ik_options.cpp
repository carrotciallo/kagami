// SPDX-License-Identifier: Apache-2.0
#include "ik_options.hpp"

#include "json_members.hpp"

#include <ozz/animation/runtime/skeleton.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

/// IkTarget::chain holds as much.
constexpr std::size_t kMaxChainName = 63;
constexpr std::size_t kMaxChains = 32;

[[nodiscard]] Result<IkOptions::Chain> parseChain(std::string name, yyjson_val const* json) {
    const std::string path = std::format("ik.chains.{}", name);
    Members m(json, path, {"joints", "pole", "foot"});
    IkOptions::Chain chain{
        .name = std::move(name), .joints = {}, .pole = m.vec3("pole", {}), .foot = {}};
    if (yyjson_obj_get(json, "foot") != nullptr) {
        chain.foot = m.number("foot", 0.0F);
    }
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (chain.name.empty() || chain.name.size() > kMaxChainName || chain.name.contains('\0')) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("ik.chains: names have 1 to {} bytes", kMaxChainName));
    }
    yyjson_val const* joints = yyjson_obj_get(json, "joints");
    if (!yyjson_is_arr(joints) || yyjson_arr_size(joints) != chain.joints.size()) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}.joints: expected the names of three joints", path));
    }
    for (std::size_t i = 0; i < chain.joints.size(); ++i) {
        yyjson_val const* joint = yyjson_arr_get(joints, i);
        if (!yyjson_is_str(joint)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}.joints: expected the names of three joints", path));
        }
        chain.joints.at(i) = std::string(yyjson_get_str(joint), yyjson_get_len(joint));
    }
    const float size = length(chain.pole);
    if (!(size > 0.0F) || !std::isfinite(size)) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}.pole: expected a direction [x, y, z]", path));
    }
    chain.pole = normalize(chain.pole);
    if (chain.foot && (!(*chain.foot >= 0.0F) || !std::isfinite(*chain.foot))) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}.foot: expected a height of at least 0", path));
    }
    return chain;
}

[[nodiscard]] Result<std::uint16_t> jointNamed(const ozz::animation::Skeleton& skeleton,
                                               std::string_view name) {
    const auto names = skeleton.joint_names();
    const auto same = [name](const char* joint) { return joint == name; };
    if (std::ranges::count_if(names, same) != 1) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("ik: '{}' is not the name of exactly one joint", name));
    }
    return static_cast<std::uint16_t>(std::ranges::find_if(names, same) - names.begin());
}

[[nodiscard]] bool isBelow(const ozz::animation::Skeleton& skeleton, int joint, int ancestor) {
    const auto parents = skeleton.joint_parents();
    int at = parents[static_cast<std::size_t>(joint)];
    while (at > ancestor) { // Parents come first.
        at = parents[static_cast<std::size_t>(at)];
    }
    return at == ancestor;
}

} // namespace

Result<IkOptions> parseIkOptions(yyjson_val const* ik) {
    IkOptions options;
    if (ik == nullptr) {
        return options;
    }
    Members m(ik, "ik", {"hips", "chains"});
    options.hips = m.text("hips");
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    yyjson_val const* chains = yyjson_obj_get(ik, "chains");
    if (!yyjson_is_obj(chains) || yyjson_obj_size(chains) == 0 ||
        yyjson_obj_size(chains) > kMaxChains) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("ik.chains: expected 1 to {} chains by name", kMaxChains));
    }
    std::size_t index = 0;
    std::size_t count = 0;
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    yyjson_obj_foreach(chains, index, count, key, value) {
        auto chain = parseChain(std::string(yyjson_get_str(key), yyjson_get_len(key)), value);
        if (!chain) {
            return std::unexpected(chain.error());
        }
        if (std::ranges::contains(options.chains, chain->name, &IkOptions::Chain::name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("ik.chains: two chains are called '{}'", chain->name));
        }
        if (chain->foot && options.hips.empty()) {
            return makeError(ErrorCode::InvalidArgument,
                             R"(ik: a chain with a "foot" needs the joint "hips")");
        }
        options.chains.push_back(std::move(*chain));
    }
    return options;
}

Result<animation::IkRig> resolveIk(const IkOptions& options,
                                   const ozz::animation::Skeleton& skeleton) {
    animation::IkRig rig;
    if (!options.hips.empty()) {
        const auto hips = jointNamed(skeleton, options.hips);
        if (!hips) {
            return std::unexpected(hips.error());
        }
        rig.hips = *hips;
    }
    for (const IkOptions::Chain& source : options.chains) {
        animation::IkChain chain{
            .name = source.name, .joints = {}, .pole = source.pole, .foot = source.foot};
        for (std::size_t i = 0; i < chain.joints.size(); ++i) {
            const auto joint = jointNamed(skeleton, source.joints.at(i));
            if (!joint) {
                return std::unexpected(joint.error());
            }
            if (i > 0 && !isBelow(skeleton, *joint, chain.joints.at(i - 1))) {
                return makeError(ErrorCode::InvalidArgument,
                                 std::format("ik.chains.{}: '{}' is not below '{}'", source.name,
                                             source.joints.at(i), source.joints.at(i - 1)));
            }
            chain.joints.at(i) = *joint;
        }
        if (source.foot && !isBelow(skeleton, chain.joints[0], rig.hips)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("ik.chains.{}: '{}' is not below the hips", source.name,
                                         source.joints[0]));
        }
        rig.chains.push_back(std::move(chain));
    }
    return rig;
}

} // namespace kagami::cooker
