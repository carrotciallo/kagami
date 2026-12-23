// SPDX-License-Identifier: Apache-2.0
#include "animation_keys.hpp"

#include <cgltf.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>

namespace kagami::cooker {
namespace {

using Value = std::array<float, 4>;

/// Samples per second of a cubic spline, which ozz replaces by linear segments.
constexpr float kSplineRate = 60.0F;
/// The widest rotation between two keys: ozz interpolates the quaternion linearly, and up to here
/// that stays within 0.01 degrees of glTF's constant angular speed.
constexpr float kMaxKeyAngle = std::numbers::pi_v<float> / 18.0F;

[[nodiscard]] float dot(const Value& a, const Value& b) {
    return (a[0] * b[0]) + (a[1] * b[1]) + (a[2] * b[2]) + (a[3] * b[3]);
}

[[nodiscard]] Value normalized(const Value& v) {
    const float scale = 1.0F / std::sqrt(dot(v, v));
    return {v[0] * scale, v[1] * scale, v[2] * scale, v[3] * scale};
}

/// Reads the keys of one sampler and rewrites every interpolation as linear segments.
class SamplerReader {
public:
    SamplerReader(const cgltf_animation_sampler& sampler, bool rotation)
        : sampler_(&sampler), width_(rotation ? 4 : 3), rotation_(rotation) {}

    [[nodiscard]] Result<std::vector<AnimationKey>> keys() const {
        const std::size_t count = sampler_->input->count;
        const std::size_t perKey =
            sampler_->interpolation == cgltf_interpolation_type_cubic_spline ? 3 : 1;
        if (count == 0 || sampler_->output->count != count * perKey ||
            cgltf_num_components(sampler_->output->type) != width_) {
            return makeError(ErrorCode::InvalidArgument,
                             "an animation sampler has no key or not one value per key");
        }
        std::vector<AnimationKey> out;
        for (std::size_t i = 0; i < count; ++i) {
            const AnimationKey key = keyAt(i);
            const bool ordered = out.empty() ? key.time >= 0.0F : key.time > keyAt(i - 1).time;
            const bool usable = std::isfinite(key.time) && std::isfinite(dot(key.value, key.value));
            if (!ordered || !usable || (rotation_ && !(dot(key.value, key.value) > 0.0F))) {
                return makeError(ErrorCode::InvalidArgument,
                                 "the keys of an animation sampler are unordered or not finite");
            }
            if (i > 0) {
                appendBetween(out, i - 1);
            }
            out.push_back(key);
        }
        return out;
    }

private:
    [[nodiscard]] Value read(std::size_t element) const {
        Value value{};
        cgltf_accessor_read_float(sampler_->output, element, value.data(), width_);
        return value;
    }

    [[nodiscard]] AnimationKey keyAt(std::size_t i) const {
        AnimationKey key;
        cgltf_accessor_read_float(sampler_->input, i, &key.time, 1);
        const bool cubic = sampler_->interpolation == cgltf_interpolation_type_cubic_spline;
        key.value = read(cubic ? (3 * i) + 1 : i);
        return key;
    }

    /// The extra keys between source keys `i` and `i + 1`.
    void appendBetween(std::vector<AnimationKey>& out, std::size_t i) const {
        const AnimationKey a = keyAt(i);
        const AnimationKey b = keyAt(i + 1);
        const float span = b.time - a.time;
        switch (sampler_->interpolation) {
        case cgltf_interpolation_type_step: {
            // Hold the value until just before the next key.
            const float end = b.time * (1.0F - 1e-5F);
            if (end > a.time) {
                out.push_back({.time = end, .value = a.value});
            }
            return;
        }
        case cgltf_interpolation_type_cubic_spline: {
            const Value leave = read((3 * i) + 2);
            const Value arrive = read(3 * (i + 1));
            fill(out, a, b, std::ceil(span * kSplineRate), [&](float s) {
                const float s2 = s * s;
                const float s3 = s2 * s;
                Value v{};
                for (std::size_t c = 0; c < v.size(); ++c) {
                    v.at(c) = (((2.0F * s3) - (3.0F * s2) + 1.0F) * a.value.at(c)) +
                              ((s3 - (2.0F * s2) + s) * span * leave.at(c)) +
                              (((3.0F * s2) - (2.0F * s3)) * b.value.at(c)) +
                              ((s3 - s2) * span * arrive.at(c));
                }
                return v;
            });
            return;
        }
        case cgltf_interpolation_type_linear:
        case cgltf_interpolation_type_max_enum: // Never produced by the parser.
            break;
        }
        if (!rotation_) {
            return;
        }
        const Value from = normalized(a.value);
        Value to = normalized(b.value);
        if (dot(from, to) < 0.0F) { // The shorter way round.
            to = {-to[0], -to[1], -to[2], -to[3]};
        }
        const float half = std::acos(std::min(dot(from, to), 1.0F));
        fill(out, a, b, std::ceil(2.0F * half / kMaxKeyAngle), [&](float s) {
            const float u = std::sin((1.0F - s) * half) / std::sin(half);
            const float w = std::sin(s * half) / std::sin(half);
            Value v{};
            for (std::size_t c = 0; c < v.size(); ++c) {
                v.at(c) = (u * from.at(c)) + (w * to.at(c));
            }
            return v;
        });
    }

    /// The inner points of `steps` equal parts of a segment.
    static void fill(std::vector<AnimationKey>& out, const AnimationKey& a, const AnimationKey& b,
                     float steps, const auto& valueAt) {
        for (int k = 1; k < static_cast<int>(steps); ++k) {
            const float s = static_cast<float>(k) / steps;
            const float time = a.time + (s * (b.time - a.time));
            if (time > out.back().time && time < b.time) {
                out.push_back({.time = time, .value = valueAt(s)});
            }
        }
    }

    const cgltf_animation_sampler* sampler_;
    std::size_t width_;
    bool rotation_;
};

} // namespace

Result<std::vector<AnimationKey>> linearKeys(const cgltf_animation_sampler& sampler,
                                             bool rotation) {
    auto keys = SamplerReader(sampler, rotation).keys();
    if (keys && rotation) {
        for (AnimationKey& key : *keys) {
            key.value = normalized(key.value);
        }
    }
    return keys;
}

} // namespace kagami::cooker
