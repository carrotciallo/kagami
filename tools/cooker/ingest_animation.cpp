// SPDX-License-Identifier: Apache-2.0
#include "ingest_animation.hpp"

#include "animation_keys.hpp"
#include "root_motion.hpp"

#include <cgltf.h>
#include <ozz/animation/offline/animation_builder.h>
#include <ozz/animation/offline/animation_optimizer.h>
#include <ozz/animation/offline/raw_animation.h>
#include <ozz/animation/offline/raw_skeleton.h>
#include <ozz/animation/offline/skeleton_builder.h>
#include <ozz/animation/runtime/animation.h>
#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/io/archive.h>
#include <ozz/base/io/stream.h>
#include <ozz/base/maths/simd_math.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace kagami::cooker {
namespace {

using ozz::animation::offline::RawAnimation;
using ozz::animation::offline::RawSkeleton;

constexpr std::uint32_t kUnusedNode = 0xffffffffU;
/// Names reach gameplay as string64 values (docs/animation.md §5).
constexpr std::size_t kMaxClipName = 63;
/// Key reduction: the error it may cause at a point 1 m away from the joint.
constexpr float kKeyTolerance = 1e-4F;
/// A clip seeks from the last of its key snapshots, this many seconds apart.
constexpr float kSnapshotInterval = 1.0F;
/// Length of a clip whose keys are all at 0: a pose.
constexpr float kPoseDuration = 1.0F;

[[nodiscard]] std::span<const cgltf_node> nodesOf(const cgltf_data& data) {
    return {data.nodes, data.nodes_count};
}

[[nodiscard]] std::string_view nameOf(const char* name) {
    return name != nullptr ? name : "";
}

template <typename T>
[[nodiscard]] std::vector<std::byte> archiveOf(const T& object) {
    ozz::io::MemoryStream stream;
    ozz::io::OArchive archive(&stream);
    archive << object;
    std::vector<std::byte> bytes(stream.Size());
    stream.Seek(0, ozz::io::Stream::kSet);
    stream.Read(bytes.data(), bytes.size());
    return bytes;
}

/// Whether a channel moves the transform of a node; the others are morph weights.
[[nodiscard]] bool movesNode(const cgltf_animation_channel& channel) {
    return channel.target_node != nullptr &&
           (channel.target_path == cgltf_animation_path_type_translation ||
            channel.target_path == cgltf_animation_path_type_rotation ||
            channel.target_path == cgltf_animation_path_type_scale);
}

/// The nodes a clip moves directly.
[[nodiscard]] Result<std::vector<bool>> animatedNodes(const cgltf_data& data) {
    std::vector<bool> animated(data.nodes_count, false);
    for (const cgltf_animation& clip : std::span(data.animations, data.animations_count)) {
        for (const cgltf_animation_channel& channel :
             std::span(clip.channels, clip.channels_count)) {
            if (channel.target_path == cgltf_animation_path_type_weights) {
                return makeError(ErrorCode::Unsupported,
                                 std::format("animation '{}' moves morph targets, which are not "
                                             "supported",
                                             nameOf(clip.name)));
            }
            if (movesNode(channel)) {
                animated[cgltf_node_index(&data, channel.target_node)] = true;
            }
        }
    }
    return animated;
}

/// The skeleton's nodes, parents before children and each subtree contiguous: the joint order of
/// ozz::animation::offline::SkeletonBuilder.
struct JointOrder {
    std::vector<const cgltf_node*> nodes; ///< By joint.
    std::vector<std::uint32_t> joints;    ///< By node; kUnusedNode outside the skeleton.
};

[[nodiscard]] Result<JointOrder> orderJoints(const cgltf_data& data,
                                             const std::vector<bool>& animated) {
    std::vector<bool> used(data.nodes_count, false);
    const auto use = [&](const cgltf_node* node) {
        for (; node != nullptr && !used[cgltf_node_index(&data, node)]; node = node->parent) {
            used[cgltf_node_index(&data, node)] = true;
        }
    };
    for (const cgltf_skin& skin : std::span(data.skins, data.skins_count)) {
        std::ranges::for_each(std::span(skin.joints, skin.joints_count), use);
    }
    for (const cgltf_node& node : nodesOf(data)) {
        if (animated[cgltf_node_index(&data, &node)]) {
            use(&node);
        }
    }
    JointOrder order;
    order.joints.assign(data.nodes_count, kUnusedNode);
    std::vector<const cgltf_node*> pending;
    for (const cgltf_node& node : nodesOf(data) | std::views::reverse) {
        if (node.parent == nullptr) {
            pending.push_back(&node);
        }
    }
    while (!pending.empty()) {
        const cgltf_node* node = pending.back();
        pending.pop_back();
        const cgltf_size index = cgltf_node_index(&data, node);
        if (!used[index]) {
            continue;
        }
        order.joints[index] = static_cast<std::uint32_t>(order.nodes.size());
        order.nodes.push_back(node);
        for (const cgltf_node* child :
             std::span(node->children, node->children_count) | std::views::reverse) {
            pending.push_back(child);
        }
    }
    if (order.nodes.size() > animation::kMaxJoints) {
        return makeError(ErrorCode::Unsupported,
                         std::format("the skeleton has {} joints; at most {} are supported",
                                     order.nodes.size(), animation::kMaxJoints));
    }
    return order;
}

[[nodiscard]] ozz::math::Float4x4 fromColumns(const std::array<float, 16>& m) {
    ozz::math::Float4x4 out;
    for (std::size_t c = 0; c < 4; ++c) {
        out.cols[c] = ozz::math::simd_float4::LoadPtrU(std::span(m).subspan(4 * c, 4).data());
    }
    return out;
}

[[nodiscard]] gpu::Float3x4 rowsOf(const std::array<float, 16>& m) {
    gpu::Float3x4 out{};
    for (std::size_t r = 0; r < 3; ++r) {
        out.rows.at(r) = {.x = m.at(r), .y = m.at(4 + r), .z = m.at(8 + r), .w = m.at(12 + r)};
    }
    return out;
}

/// The local transform of a node at rest.
[[nodiscard]] Result<ozz::math::Transform> restOf(const cgltf_node& node) {
    if (node.has_matrix == 0) {
        const auto& t = node.translation;
        const auto& r = node.rotation;
        const auto& s = node.scale;
        return ozz::math::Transform{.translation = {t[0], t[1], t[2]},
                                    .rotation = {r[0], r[1], r[2], r[3]},
                                    .scale = {s[0], s[1], s[2]}};
    }
    std::array<float, 16> matrix{};
    std::ranges::copy(node.matrix, matrix.begin());
    ozz::math::SimdFloat4 translation;
    ozz::math::SimdFloat4 rotation;
    ozz::math::SimdFloat4 scale;
    if (!ozz::math::ToAffine(fromColumns(matrix), &translation, &rotation, &scale)) {
        return makeError(ErrorCode::Unsupported,
                         std::format("the matrix of joint '{}' has no translation, rotation and "
                                     "scale",
                                     nameOf(node.name)));
    }
    ozz::math::Transform out{};
    ozz::math::Store3PtrU(translation, &out.translation.x);
    ozz::math::StorePtrU(rotation, &out.rotation.x);
    ozz::math::Store3PtrU(scale, &out.scale.x);
    return out;
}

[[nodiscard]] Result<ozz::unique_ptr<ozz::animation::Skeleton>>
buildSkeleton(const JointOrder& order, std::span<const ozz::math::Transform> rest) {
    std::vector<RawSkeleton::Joint> joints(order.nodes.size());
    RawSkeleton raw;
    // Children follow their parent, so walking backwards completes each joint before it moves
    // into its parent; inserting at the front restores the order of siblings.
    for (std::size_t i = joints.size(); i-- > 0;) {
        const cgltf_node& node = *order.nodes[i];
        joints[i].name = nameOf(node.name);
        joints[i].transform = rest[i];
        RawSkeleton::Joint::Children* siblings = &raw.roots;
        if (node.parent != nullptr) {
            const auto parent = std::ranges::find(order.nodes, node.parent);
            siblings = &joints[static_cast<std::size_t>(parent - order.nodes.begin())].children;
        }
        siblings->insert(siblings->begin(), std::move(joints[i]));
    }
    auto skeleton = ozz::animation::offline::SkeletonBuilder()(raw);
    if (skeleton == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "ozz rejected the skeleton");
    }
    return skeleton;
}

[[nodiscard]] Result<void> readChannel(const cgltf_animation_channel& channel,
                                       RawAnimation::JointTrack& track, float& duration) {
    const bool rotation = channel.target_path == cgltf_animation_path_type_rotation;
    const auto keys = linearKeys(*channel.sampler, rotation);
    if (!keys) {
        return std::unexpected(keys.error());
    }
    duration = std::max(duration, keys->back().time);
    for (const AnimationKey& key : *keys) {
        if (rotation) {
            const std::array<float, 4>& q = key.value;
            track.rotations.push_back({.time = key.time, .value = {q[0], q[1], q[2], q[3]}});
            continue;
        }
        const ozz::math::Float3 value(key.value[0], key.value[1], key.value[2]);
        if (channel.target_path == cgltf_animation_path_type_translation) {
            track.translations.push_back({.time = key.time, .value = value});
        } else {
            track.scales.push_back({.time = key.time, .value = value});
        }
    }
    return {};
}

/// The joint `name`, and before it its ancestors from the root on.
[[nodiscard]] Result<std::vector<RawAnimation::JointTrack*>> tracksTo(const cgltf_data& data,
                                                                      const JointOrder& order,
                                                                      std::string_view name,
                                                                      RawAnimation& animation) {
    const auto named = [name](const cgltf_node* node) { return nameOf(node->name) == name; };
    if (std::ranges::count_if(order.nodes, named) != 1) {
        return makeError(
            ErrorCode::InvalidArgument,
            std::format("rootMotion: '{}' is not the name of exactly one joint", name));
    }
    std::vector<RawAnimation::JointTrack*> out;
    for (const cgltf_node* node = *std::ranges::find_if(order.nodes, named); node != nullptr;
         node = node->parent) {
        out.push_back(&animation.tracks[order.joints[cgltf_node_index(&data, node)]]);
    }
    std::ranges::reverse(out);
    return out;
}

/// Moves what `options` say about the clip into `clip` and its root motion out of `raw`.
[[nodiscard]] Result<void> applyOptions(const cgltf_data& data, const JointOrder& order,
                                        const ClipOptions& options, RawAnimation& raw,
                                        animation::AnimationSource::Clip& clip) {
    if (raw.duration < animation::kMinGameplayClip) {
        return makeError(ErrorCode::InvalidArgument,
                         "a clip with events or root motion lasts at least 1/60 s");
    }
    if (!options.events.empty() && options.events.back().seconds > raw.duration) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("the event '{}' comes after the end of the clip, {} s",
                                     options.events.back().name, raw.duration));
    }
    clip.events = options.events;
    if (options.rootJoint.empty()) {
        return {};
    }
    const auto tracks = tracksTo(data, order, options.rootJoint, raw);
    if (!tracks) {
        return std::unexpected(tracks.error());
    }
    auto root = extractRootMotion(*tracks, raw.duration);
    if (!root) {
        return std::unexpected(root.error());
    }
    clip.root = std::move(*root);
    return {};
}

/// The content of a clip but for its name; `options` may be null.
[[nodiscard]] Result<animation::AnimationSource::Clip>
buildClip(const cgltf_data& data, const cgltf_animation& source, const JointOrder& order,
          std::span<const ozz::math::Transform> rest, const ozz::animation::Skeleton& skeleton,
          const ClipOptions* options) {
    RawAnimation raw;
    raw.duration = 0.0F;
    raw.tracks.resize(order.nodes.size());
    for (const cgltf_animation_channel& channel :
         std::span(source.channels, source.channels_count)) {
        if (!movesNode(channel)) {
            continue;
        }
        const std::uint32_t joint = order.joints[cgltf_node_index(&data, channel.target_node)];
        if (auto read = readChannel(channel, raw.tracks[joint], raw.duration); !read) {
            return std::unexpected(read.error());
        }
    }
    if (!(raw.duration > 0.0F)) {
        raw.duration = kPoseDuration;
    }
    // ozz reads a track without keys as the identity, glTF as the rest pose.
    for (std::size_t i = 0; i < rest.size(); ++i) {
        RawAnimation::JointTrack& track = raw.tracks[i];
        if (track.translations.empty()) {
            track.translations.push_back({.time = 0.0F, .value = rest[i].translation});
        }
        if (track.rotations.empty()) {
            track.rotations.push_back({.time = 0.0F, .value = rest[i].rotation});
        }
        if (track.scales.empty()) {
            track.scales.push_back({.time = 0.0F, .value = rest[i].scale});
        }
    }
    animation::AnimationSource::Clip clip;
    if (options != nullptr) {
        if (auto applied = applyOptions(data, order, *options, raw, clip); !applied) {
            return std::unexpected(applied.error());
        }
    }
    ozz::animation::offline::AnimationOptimizer optimizer;
    optimizer.setting = {kKeyTolerance, 1.0F};
    RawAnimation reduced;
    if (!optimizer(raw, skeleton, &reduced)) {
        return makeError(ErrorCode::InvalidArgument, "two channels move the same property");
    }
    ozz::animation::offline::AnimationBuilder builder;
    builder.iframe_interval = kSnapshotInterval;
    const auto animation = builder(reduced);
    if (animation == nullptr) {
        return makeError(ErrorCode::InvalidArgument, "ozz rejected the animation");
    }
    clip.stream = archiveOf(*animation);
    return clip;
}

[[nodiscard]] Result<void> addClips(const cgltf_data& data, const JointOrder& order,
                                    std::span<const ozz::math::Transform> rest,
                                    const ozz::animation::Skeleton& skeleton,
                                    std::span<const ClipOptions> options,
                                    animation::AnimationSource& out) {
    for (const cgltf_animation& source : std::span(data.animations, data.animations_count)) {
        std::string name(nameOf(source.name));
        if (name.empty()) {
            name = std::format("clip/{}", out.clips.size());
        }
        if (name.size() > kMaxClipName ||
            std::ranges::contains(out.clips, name, &animation::AnimationSource::Clip::name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("animation name '{}' is taken or longer than {} bytes",
                                         name, kMaxClipName));
        }
        const auto described = std::ranges::find(options, name, &ClipOptions::clip);
        auto clip = buildClip(data, source, order, rest, skeleton,
                              described != options.end() ? &*described : nullptr);
        if (!clip) {
            return std::unexpected(Error{
                clip.error().code, std::format("animation '{}': {}", name, clip.error().message)});
        }
        clip->name = std::move(name);
        out.clips.push_back(std::move(*clip));
    }
    for (const ClipOptions& option : options) {
        if (!std::ranges::contains(out.clips, option.clip,
                                   &animation::AnimationSource::Clip::name)) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("clips.{}: the model has no such clip", option.clip));
        }
    }
    return {};
}

[[nodiscard]] Result<void> addSkins(const cgltf_data& data, const JointOrder& order,
                                    animation::AnimationSource& out) {
    for (const cgltf_skin& source : std::span(data.skins, data.skins_count)) {
        const cgltf_accessor* matrices = source.inverse_bind_matrices;
        if (source.joints_count == 0 ||
            (matrices != nullptr &&
             (matrices->count < source.joints_count || matrices->type != cgltf_type_mat4))) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("skin '{}' has no joints or too few inverse bind matrices",
                                         nameOf(source.name)));
        }
        animation::Skin skin;
        for (cgltf_size i = 0; i < source.joints_count; ++i) {
            const cgltf_node* node = std::span(source.joints, source.joints_count)[i];
            std::array<float, 16> matrix{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            if (matrices != nullptr) {
                cgltf_accessor_read_float(matrices, i, matrix.data(), matrix.size());
            }
            skin.joints.push_back(
                static_cast<std::uint16_t>(order.joints[cgltf_node_index(&data, node)]));
            skin.inverseBind.push_back(rowsOf(matrix));
        }
        out.skins.push_back(std::move(skin));
    }
    return {};
}

/// Model space to the space of `node` at rest.
[[nodiscard]] Result<gpu::Float3x4> inverseRestOf(const cgltf_node& node) {
    std::array<float, 16> rest{};
    cgltf_node_transform_world(&node, rest.data());
    ozz::math::SimdInt4 invertible;
    const ozz::math::Float4x4 inverse = ozz::math::Invert(fromColumns(rest), &invertible);
    if (!ozz::math::AreAllTrue1(invertible)) {
        return makeError(
            ErrorCode::Unsupported,
            std::format("node '{}' moves a mesh and is scaled to zero at rest", nameOf(node.name)));
    }
    std::array<float, 16> columns{};
    for (std::size_t c = 0; c < 4; ++c) {
        ozz::math::StorePtrU(inverse.cols[c], std::span(columns).subspan(4 * c, 4).data());
    }
    return rowsOf(columns);
}

/// Skins of a single joint for the nodes with a mesh of their own that a clip moves. Their
/// vertices are cooked at rest, so the inverse bind matrix is the inverse of the rest transform.
[[nodiscard]] Result<void> addRigidSkins(const cgltf_data& data, const JointOrder& order,
                                         const std::vector<bool>& animated, Rig& rig) {
    rig.rigidSkins.assign(data.nodes_count, runtime::cooked::kNoSkin);
    for (const cgltf_node& node : nodesOf(data)) {
        const cgltf_node* mover = &node;
        while (mover != nullptr && !animated[cgltf_node_index(&data, mover)]) {
            mover = mover->parent;
        }
        if (node.mesh == nullptr || node.skin != nullptr || mover == nullptr) {
            continue;
        }
        // A static mesh below a moving node is not a joint itself: `mover` carries it.
        const auto inverse = inverseRestOf(*mover);
        if (!inverse) {
            return std::unexpected(inverse.error());
        }
        const cgltf_size index = cgltf_node_index(&data, &node);
        rig.rigidSkins[index] = static_cast<std::uint32_t>(rig.source.skins.size());
        rig.source.skins.push_back(
            {.joints = {static_cast<std::uint16_t>(order.joints[cgltf_node_index(&data, mover)])},
             .inverseBind = {*inverse}});
    }
    return {};
}

/// The skin of the joint named `head`. Its bind pose is the one its glTF skin gives it, so its
/// palette is the turn of the head against the mesh as modelled, whatever pose the file rests in.
[[nodiscard]] Result<void> addHeadSkin(const cgltf_data& data, const JointOrder& order,
                                       std::string_view head, Rig& rig) {
    const auto named = [head](const cgltf_node* node) { return nameOf(node->name) == head; };
    if (std::ranges::count_if(order.nodes, named) != 1) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("head: '{}' is not the name of exactly one joint", head));
    }
    const cgltf_node& node = **std::ranges::find_if(order.nodes, named);
    const std::uint32_t joint = order.joints[cgltf_node_index(&data, &node)];
    animation::Skin skin{.joints = {static_cast<std::uint16_t>(joint)}, .inverseBind = {}};
    for (const animation::Skin& source : rig.source.skins) {
        const auto found = std::ranges::find(source.joints, skin.joints.front());
        if (found != source.joints.end()) {
            skin.inverseBind.push_back(
                source.inverseBind[static_cast<std::size_t>(found - source.joints.begin())]);
            break;
        }
    }
    if (skin.inverseBind.empty()) {
        const auto inverse = inverseRestOf(node);
        if (!inverse) {
            return std::unexpected(inverse.error());
        }
        skin.inverseBind.push_back(*inverse);
    }
    rig.headSkin = static_cast<std::uint32_t>(rig.source.skins.size());
    rig.source.skins.push_back(std::move(skin));
    return {};
}

/// Four weights as unorm16 that sum to 65535; the largest one takes the rounding error.
[[nodiscard]] std::array<std::uint32_t, 4> quantize(const std::array<float, 4>& weights,
                                                    float sum) {
    std::array<std::uint32_t, 4> out{};
    std::uint32_t rest = 65535;
    for (std::size_t k = 0; k < out.size(); ++k) {
        out.at(k) = static_cast<std::uint32_t>(weights.at(k) / sum * 65535.0F);
        out.at(k) = std::min(out.at(k), rest);
        rest -= out.at(k);
    }
    *std::ranges::max_element(out) += rest;
    return out;
}

} // namespace

Result<Rig> ingestRig(const cgltf_data& data, std::string_view head,
                      std::span<const ClipOptions> clips, const IkOptions& ik) {
    Rig rig;
    rig.rigidSkins.assign(data.nodes_count, runtime::cooked::kNoSkin);
    const auto animated = animatedNodes(data);
    if (!animated) {
        return std::unexpected(animated.error());
    }
    const auto order = orderJoints(data, *animated);
    if (!order) {
        return std::unexpected(order.error());
    }
    if (order->nodes.empty()) {
        return rig;
    }
    std::vector<ozz::math::Transform> rest;
    for (const cgltf_node* node : order->nodes) {
        const auto transform = restOf(*node);
        if (!transform) {
            return std::unexpected(transform.error());
        }
        rest.push_back(*transform);
    }
    const auto skeleton = buildSkeleton(*order, rest);
    if (!skeleton) {
        return std::unexpected(skeleton.error());
    }
    rig.source.skeleton = archiveOf(**skeleton);
    if (auto added = addSkins(data, *order, rig.source); !added) {
        return std::unexpected(added.error());
    }
    if (auto added = addRigidSkins(data, *order, *animated, rig); !added) {
        return std::unexpected(added.error());
    }
    if (!head.empty()) {
        if (auto added = addHeadSkin(data, *order, head, rig); !added) {
            return std::unexpected(added.error());
        }
    }
    if (auto added = addClips(data, *order, rest, **skeleton, clips, rig.source); !added) {
        return std::unexpected(added.error());
    }
    auto limbs = resolveIk(ik, **skeleton);
    if (!limbs) {
        return std::unexpected(limbs.error());
    }
    rig.source.ik = std::move(*limbs);
    return rig;
}

Result<std::vector<gpu::SkinInfluence>> ingestInfluences(const cgltf_primitive& primitive,
                                                         const cgltf_skin& skin) {
    const cgltf_accessor* joints = nullptr;
    const cgltf_accessor* weights = nullptr;
    cgltf_size vertices = 0;
    for (const cgltf_attribute& a : std::span(primitive.attributes, primitive.attributes_count)) {
        if (a.type == cgltf_attribute_type_joints && a.index > 0) {
            return makeError(ErrorCode::Unsupported,
                             "a skinned primitive has more than four influences per vertex");
        }
        if (a.type == cgltf_attribute_type_joints) {
            joints = a.data;
        } else if (a.type == cgltf_attribute_type_weights && a.index == 0) {
            weights = a.data;
        } else if (a.type == cgltf_attribute_type_position) {
            vertices = a.data->count;
        }
    }
    if (joints == nullptr || weights == nullptr || joints->count < vertices ||
        weights->count < vertices) {
        return makeError(ErrorCode::InvalidArgument,
                         "a primitive of a skinned node lacks JOINTS_0 or WEIGHTS_0");
    }
    std::vector<gpu::SkinInfluence> out(vertices);
    for (cgltf_size i = 0; i < vertices; ++i) {
        std::array<cgltf_uint, 4> joint{};
        std::array<float, 4> weight{};
        cgltf_accessor_read_uint(joints, i, joint.data(), joint.size());
        cgltf_accessor_read_float(weights, i, weight.data(), weight.size());
        const float sum = weight[0] + weight[1] + weight[2] + weight[3];
        if (!(sum > 0.0F) || !std::isfinite(sum) || std::ranges::min(weight) < 0.0F) {
            return makeError(
                ErrorCode::InvalidArgument,
                std::format("vertex {} of a skinned primitive has no valid weights", i));
        }
        const std::array<std::uint32_t, 4> quantized = quantize(weight, sum);
        for (std::size_t k = 0; k < joint.size(); ++k) {
            if (quantized.at(k) == 0) {
                joint.at(k) = 0;
            }
            if (joint.at(k) >= skin.joints_count) {
                return makeError(
                    ErrorCode::InvalidArgument,
                    std::format("vertex {} of a skinned primitive names joint {} of {}", i,
                                joint.at(k), skin.joints_count));
            }
        }
        out[i] = {.joints = {joint[0] | (joint[1] << 16U), joint[2] | (joint[3] << 16U)},
                  .weights = {quantized[0] | (quantized[1] << 16U),
                              quantized[2] | (quantized[3] << 16U)}};
    }
    return out;
}

gpu::SkinInfluence rigidInfluence() {
    return {.joints = {0, 0}, .weights = {65535, 0}};
}

} // namespace kagami::cooker
