// SPDX-License-Identifier: Apache-2.0
#pragma once

// Pose evaluation (docs/animation.md §2): the skeleton, skins and clips of one model, and the joint
// matrices of a clip at a time. A pose is a pure function of its inputs, bit-identical on every
// machine, so gameplay state holds only the clip and the time.

#include <kagami/core/error.hpp>
#include <kagami/shader_lib/types.hpp>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::animation {

/// The most joints of a skeleton.
inline constexpr std::uint32_t kMaxJoints = 1024;

/// The joints that move a mesh. gpu::SkinInfluence::joints index these arrays.
struct Skin {
    std::vector<std::uint16_t> joints;      ///< Skeleton joint of each entry.
    std::vector<gpu::Float3x4> inverseBind; ///< Mesh space to the space of that joint at bind.
};

/// The content of a .kanim. `skeleton` and the clip streams are ozz archives.
struct AnimationSource {
    struct Clip {
        std::string name; ///< Unique in the set.
        std::vector<std::byte> stream;
    };
    std::vector<std::byte> skeleton;
    std::vector<Skin> skins;
    std::vector<Clip> clips;
};

[[nodiscard]] std::vector<std::byte> writeAnimationSet(const AnimationSource& source);

/// The model-space matrix of every joint, with the working memory of the evaluation. Reuse one for
/// any number of evaluations, of any sets, on one thread at a time.
class Pose {
public:
    Pose();
    ~Pose();
    Pose(Pose&&) noexcept;
    Pose& operator=(Pose&&) noexcept;
    Pose(const Pose&) = delete;
    Pose& operator=(const Pose&) = delete;

    /// Joint space to model space, by skeleton joint; empty before the first evaluation.
    [[nodiscard]] std::span<const gpu::Float3x4> joints() const noexcept;

private:
    friend class AnimationSet;
    struct Data;
    std::unique_ptr<Data> data_;
};

/// A loaded .kanim. Immutable; evaluations may run on several threads, each with its own Pose.
class AnimationSet {
public:
    /// `bytes` must be the output of writeAnimationSet whose bytes were checked against a hash:
    /// only the ranges between its records are validated.
    [[nodiscard]] static Result<AnimationSet> load(std::span<const std::byte> bytes);
    ~AnimationSet();
    AnimationSet(AnimationSet&&) noexcept;
    AnimationSet& operator=(AnimationSet&&) noexcept;
    AnimationSet(const AnimationSet&) = delete;
    AnimationSet& operator=(const AnimationSet&) = delete;

    [[nodiscard]] std::uint32_t jointCount() const noexcept;
    [[nodiscard]] std::span<const Skin> skins() const noexcept;
    [[nodiscard]] std::uint32_t clipCount() const noexcept;
    [[nodiscard]] std::string_view clipName(std::uint32_t clip) const;
    /// Seconds, above 0.
    [[nodiscard]] float clipDuration(std::uint32_t clip) const;
    [[nodiscard]] std::optional<std::uint32_t> findClip(std::string_view name) const;

    /// The pose of `clip` at `seconds` (finite), wrapped into the clip when `loop` is set and else
    /// clamped to it.
    void evaluate(std::uint32_t clip, double seconds, bool loop, Pose& pose) const;
    /// The pose of the source file without any clip.
    void rest(Pose& pose) const;
    /// The palette of `skin` in `pose`, mesh space to model space; `out` has an entry per skin
    /// joint.
    void skinMatrices(std::uint32_t skin, const Pose& pose, std::span<gpu::Float3x4> out) const;

private:
    AnimationSet();
    struct Data;
    std::unique_ptr<Data> data_;
};

} // namespace kagami::animation
