// SPDX-License-Identifier: Apache-2.0
#pragma once

// What the meta of a model says about its limbs (docs/gameplay.md §6.3).

#include <kagami/animation/ik.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/json.hpp>
#include <kagami/core/math.hpp>

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace ozz::animation {
class Skeleton;
} // namespace ozz::animation

namespace kagami::cooker {

struct IkOptions {
    struct Chain {
        std::string name;
        std::array<std::string, 3> joints;
        Vec3 pole; ///< Unit.
        std::optional<float> foot;
    };
    std::string hips; ///< Empty for none.
    std::vector<Chain> chains;
};

/// `ik` of a meta, or no chains when it is null.
[[nodiscard]] Result<IkOptions> parseIkOptions(yyjson_val const* ik);

/// The joints of `skeleton` that `options` name.
[[nodiscard]] Result<animation::IkRig> resolveIk(const IkOptions& options,
                                                 const ozz::animation::Skeleton& skeleton);

} // namespace kagami::cooker
