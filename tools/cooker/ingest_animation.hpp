// SPDX-License-Identifier: Apache-2.0
#pragma once

// Skeleton, skins and clips of a glTF file (docs/animation.md §3).

#include "clip_options.hpp"
#include "ik_options.hpp"

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>
#include <kagami/runtime/cooked.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

struct cgltf_data;      // NOLINT(readability-identifier-naming): cgltf's C type name.
struct cgltf_primitive; // NOLINT(readability-identifier-naming): cgltf's C type name.
struct cgltf_skin;      // NOLINT(readability-identifier-naming): cgltf's C type name.

namespace kagami::cooker {

struct Rig {
    animation::AnimationSource source; ///< The glTF skins come first, in file order.
    /// By node: the skin of a single joint for the rigid meshes of a node that a clip moves, or
    /// cooked::kNoSkin.
    std::vector<std::uint32_t> rigidSkins;
    /// Skin whose only joint is the head node, or cooked::kNoSkin.
    std::uint32_t headSkin = runtime::cooked::kNoSkin;
};

/// The rig of a file with a skin or an animation; an empty one for any other. `head` names the node
/// that carries a character's head; empty for none. `clips` describe clips of the file and
/// `ik` its limbs.
[[nodiscard]] Result<Rig> ingestRig(const cgltf_data& data, std::string_view head,
                                    std::span<const ClipOptions> clips, const IkOptions& ik);

/// JOINTS_0 and WEIGHTS_0 of a primitive that `skin` moves, one record per vertex.
[[nodiscard]] Result<std::vector<gpu::SkinInfluence>>
ingestInfluences(const cgltf_primitive& primitive, const cgltf_skin& skin);

/// One influence of weight 1 on the first joint of a skin.
[[nodiscard]] gpu::SkinInfluence rigidInfluence();

} // namespace kagami::cooker
