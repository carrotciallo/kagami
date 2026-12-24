// SPDX-License-Identifier: Apache-2.0
#pragma once

// What a Sequence component plays (docs/gameplay.md §7.2): the content of a .kseq. It names
// entities, so it holds no reference to a scene.

#include <kagami/core/error.hpp>
#include <kagami/core/guid.hpp>
#include <kagami/core/math.hpp>
#include <kagami/runtime/components.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace kagami::runtime {

inline constexpr float kMaxTimelineSeconds = 3600.0F;
inline constexpr std::size_t kMaxTimelineTracks = 32;
inline constexpr std::size_t kMaxTimelineKeys = 1024; ///< Of one list.

/// Actions of Timeline::Animation. A variant needs complete types, so they are not nested in it.
struct TimelineClip {
    std::string clip;
    float speed = 1.0F;
    bool loop = true;
};
struct TimelineState {
    std::string state;
    float fade = 0.0F; ///< Seconds.
};

/// The keys of a list ascend in `time`, which is in seconds within the duration.
struct Timeline {
    /// How the values of a key change into those of the next.
    enum class Ease : std::uint8_t {
        Step, ///< They hold, then jump.
        Linear,
        Smooth, ///< With a slow start and end.
    };
    struct Shot {
        float time = 0.0F;
        std::string camera; ///< Entity whose VirtualCamera is the view from here on.
        float blend = 0.0F; ///< Seconds that the view takes to come here; 0 cuts.
    };
    /// All keys of a track have the same members.
    struct Placement {
        float time = 0.0F;
        std::optional<Vec3d> position;
        std::optional<Quat> rotation;
        Ease ease = Ease::Linear;
    };
    /// As Placement; of the VirtualCamera of the entity.
    struct Lens {
        float time = 0.0F;
        std::optional<float> verticalFov;
        std::optional<float> focusDistance;
        std::optional<float> ev100;
        Ease ease = Ease::Linear;
    };
    /// For the Animator or the AnimationGraph of the entity.
    struct Animation {
        float time = 0.0F;
        std::variant<TimelineClip, TimelineState> action;
    };
    struct Sound {
        float time = 0.0F;
        Guid sound;
        float gain = 1.0F;
        float pitch = 1.0F;
        float minDistance = 1.0F;
        AudioBus bus = AudioBus::Effects;
        bool spatial = true; ///< At the entity, else at the listener's ears.
    };
    struct Cue { ///< A message to the script of the entity.
        float time = 0.0F;
        std::string name;
        double value = 0.0;
    };
    struct Track {
        std::string entity;
        std::vector<Placement> placements;
        std::vector<Lens> lenses;
        std::vector<Animation> animations;
        std::vector<Sound> sounds;
        std::vector<Cue> cues;
    };

    float duration = 0.0F;
    std::vector<Shot> shots;
    std::vector<Track> tracks; ///< Of different entities.
};

/// The limits above, the order of the keys, names and ranges.
[[nodiscard]] Result<void> validateTimeline(const Timeline& timeline);
[[nodiscard]] std::vector<std::byte> writeTimeline(const Timeline& timeline);
[[nodiscard]] Result<Timeline> readTimeline(std::span<const std::byte> bytes);

/// The values at `time`: those of the first key before it, those of the last one after it. Not of
/// an empty list.
[[nodiscard]] Timeline::Placement sample(std::span<const Timeline::Placement> keys, double time);
[[nodiscard]] Timeline::Lens sample(std::span<const Timeline::Lens> keys, double time);
/// Whether the values jump at a key after `from`, up to `to`.
[[nodiscard]] bool jumps(std::span<const Timeline::Placement> keys, double from, double to);

} // namespace kagami::runtime
