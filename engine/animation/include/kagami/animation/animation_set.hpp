// SPDX-License-Identifier: Apache-2.0
#pragma once

// Pose evaluation (docs/animation.md §2): the skeleton, skins and clips of one model, and the joint
// matrices of a clip at a time. A pose is a pure function of its inputs, bit-identical on every
// machine, so gameplay state holds only the clip and the time.

#include <kagami/animation/ik.hpp>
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

/// What a clip tells the gameplay at a time (docs/gameplay.md §6.1).
struct ClipEvent {
    float seconds = 0.0F; ///< In [0, duration].
    std::string name;
};

/// A motion of a model over the ground: a turn about +Y through the origin, then a move.
struct GroundMotion {
    double x = 0.0;
    double z = 0.0;
    double yaw = 0.0; ///< Radians, not wrapped.
};
/// `a`, then `b` in the frame that `a` led to.
[[nodiscard]] GroundMotion then(const GroundMotion& a, const GroundMotion& b) noexcept;

/// A clip with events or root motion lasts at least this long, which bounds the loops of a tick.
inline constexpr float kMinGameplayClip = 1.0F / 60.0F;

/// The content of a .kanim. `skeleton` and the clip streams are ozz archives.
struct AnimationSource {
    struct Clip {
        std::string name; ///< Unique in the set.
        std::vector<std::byte> stream;
        std::vector<ClipEvent> events; ///< By time.
        /// Where the root has moved the model since time 0, evenly spaced over the clip and with
        /// both ends; the joints of the stream do not have it. Empty: the clip has no root motion.
        std::vector<GroundMotion> root;
    };
    std::vector<std::byte> skeleton;
    std::vector<Skin> skins;
    std::vector<Clip> clips;
    IkRig ik;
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

/// A clip at a time, as AnimationSet::evaluate() takes them.
struct ClipSample {
    std::optional<std::uint32_t> clip; ///< None: the rest pose.
    double seconds = 0.0;
    bool loop = false;
    float weight = 1.0F;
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

    [[nodiscard]] bool hasRootMotion(std::uint32_t clip) const;
    /// How `clip` moves the model from one time to another, over any number of loops, forwards or
    /// backwards.
    [[nodiscard]] GroundMotion rootMotion(std::uint32_t clip, double from, double to,
                                          bool loop) const;
    /// Appends the names of the events of `clip` that playing from one time to another passes, in
    /// that order: `from` counts and `to` does not, so that intervals that follow each other pass
    /// every event once. The names live as long as the set.
    void passedEvents(std::uint32_t clip, double from, double to, bool loop,
                      std::vector<std::string_view>& out) const;

    /// The pose of `clip` at `seconds` (finite), wrapped into the clip when `loop` is set and else
    /// clamped to it.
    void evaluate(std::uint32_t clip, double seconds, bool loop, Pose& pose) const;
    /// The mean of `samples`, joint by joint, by their weights, whose sum is 1.
    void blend(std::span<const ClipSample> samples, Pose& pose) const;
    /// The pose of the source file without any clip.
    void rest(Pose& pose) const;
    [[nodiscard]] const IkRig& ik() const noexcept;
    /// The joints of `pose`, of this set, for reach() and plantFeet().
    [[nodiscard]] JointTree treeOf(Pose& pose) const;
    /// The palette of `skin` in `pose`, mesh space to model space; `out` has an entry per skin
    /// joint.
    void skinMatrices(std::uint32_t skin, const Pose& pose, std::span<gpu::Float3x4> out) const;

private:
    AnimationSet();
    struct Data;
    std::unique_ptr<Data> data_;
};

} // namespace kagami::animation
