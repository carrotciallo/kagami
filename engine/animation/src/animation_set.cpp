// SPDX-License-Identifier: Apache-2.0
#include <kagami/animation/animation_set.hpp>
#include <kagami/core/assert.hpp>
#include <kagami/core/binary_io.hpp>

#include <ozz/animation/runtime/animation.h>
#include <ozz/animation/runtime/blending_job.h>
#include <ozz/animation/runtime/local_to_model_job.h>
#include <ozz/animation/runtime/sampling_job.h>
#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/io/archive.h>
#include <ozz/base/io/stream.h>
#include <ozz/base/maths/simd_math.h>
#include <ozz/base/maths/soa_transform.h>
#include <ozz/base/span.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace kagami::animation {
namespace {

constexpr std::uint32_t kMagic = 0x4D4E414B; // "KANM"
/// Bump with the record layout or the ozz version.
constexpr std::uint32_t kVersion = 3;

static_assert(ozz::animation::Skeleton::kMaxJoints == kMaxJoints);

void writeStream(BinaryWriter& out, std::span<const std::byte> bytes) {
    out.u32(static_cast<std::uint32_t>(bytes.size()));
    out.bytes(bytes);
}

template <typename T>
[[nodiscard]] bool loadArchive(std::span<const std::byte> bytes, T& object) {
    if (bytes.empty()) {
        return false;
    }
    ozz::io::MemoryStream stream;
    if (stream.Write(bytes.data(), bytes.size()) != bytes.size() ||
        stream.Seek(0, ozz::io::Stream::kSet) != 0) {
        return false;
    }
    ozz::io::IArchive archive(&stream);
    if (!archive.TestTag<T>()) {
        return false;
    }
    archive >> object;
    return true;
}

[[nodiscard]] Skin readSkin(BinaryReader& in) {
    Skin skin;
    const std::uint32_t count = in.u32();
    if (count > kMaxJoints) {
        in.fail();
        return skin;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t joint = in.u32();
        gpu::Float3x4 matrix{};
        for (gpu::Float4& row : matrix.rows) {
            row = {.x = in.f32(), .y = in.f32(), .z = in.f32(), .w = in.f32()};
        }
        skin.joints.push_back(static_cast<std::uint16_t>(std::min(joint, kMaxJoints)));
        skin.inverseBind.push_back(matrix);
    }
    return skin;
}

/// Joints beyond `count` fail the reader.
[[nodiscard]] IkRig readIk(BinaryReader& in, std::uint32_t count) {
    const auto joint = [&in, count] {
        const std::uint32_t index = in.u32();
        if (index >= count) {
            in.fail();
            return std::uint16_t{0};
        }
        return static_cast<std::uint16_t>(index);
    };
    IkRig rig{.hips = joint(), .chains = {}};
    const std::uint32_t chains = in.u32();
    for (std::uint32_t i = 0; in.ok() && i < chains; ++i) {
        IkChain& chain = rig.chains.emplace_back();
        chain.name = in.string();
        std::ranges::generate(chain.joints, joint);
        chain.pole = {.x = in.f32(), .y = in.f32(), .z = in.f32()};
        const bool leg = in.u32() != 0;
        const float height = in.f32();
        if (leg) {
            chain.foot = height;
        }
    }
    return rig;
}

[[nodiscard]] gpu::Float3x4 fromOzz(const ozz::math::Float4x4& m) {
    std::array<std::array<float, 4>, 4> columns{};
    for (std::size_t c = 0; c < 4; ++c) {
        ozz::math::StorePtrU(m.cols[c], columns.at(c).data());
    }
    gpu::Float3x4 out{};
    for (std::size_t r = 0; r < 3; ++r) {
        out.rows.at(r) = {.x = columns[0].at(r),
                          .y = columns[1].at(r),
                          .z = columns[2].at(r),
                          .w = columns[3].at(r)};
    }
    return out;
}

/// The affine product a * b.
[[nodiscard]] gpu::Float3x4 multiply(const gpu::Float3x4& a, const gpu::Float3x4& b) {
    gpu::Float3x4 out{};
    for (std::size_t r = 0; r < 3; ++r) {
        const gpu::Float4& row = a.rows.at(r);
        out.rows.at(r) = {
            .x = (row.x * b.rows[0].x) + (row.y * b.rows[1].x) + (row.z * b.rows[2].x),
            .y = (row.x * b.rows[0].y) + (row.y * b.rows[1].y) + (row.z * b.rows[2].y),
            .z = (row.x * b.rows[0].z) + (row.y * b.rows[1].z) + (row.z * b.rows[2].z),
            .w = (row.x * b.rows[0].w) + (row.y * b.rows[1].w) + (row.z * b.rows[2].w) + row.w};
    }
    return out;
}

} // namespace

struct Pose::Data {
    ozz::animation::SamplingJob::Context context;
    std::vector<ozz::math::SoaTransform> locals;
    std::vector<std::vector<ozz::math::SoaTransform>> samples; ///< Of a blend.
    std::vector<ozz::math::Float4x4> models;
    std::vector<gpu::Float3x4> joints;

    /// Joint matrices from the local transforms `input`.
    void toModel(const ozz::animation::Skeleton& skeleton,
                 ozz::span<const ozz::math::SoaTransform> input) {
        const auto count = static_cast<std::size_t>(skeleton.num_joints());
        models.resize(count);
        joints.resize(count);
        ozz::animation::LocalToModelJob job;
        job.skeleton = &skeleton;
        job.input = input;
        job.output = ozz::make_span(models);
        const bool ran = job.Run();
        KAGAMI_ASSERT(ran, "the buffers have the size of the skeleton");
        std::ranges::transform(models, joints.begin(), fromOzz);
    }
};

Pose::Pose() : data_(std::make_unique<Data>()) {}
Pose::~Pose() = default;
Pose::Pose(Pose&&) noexcept = default;
Pose& Pose::operator=(Pose&&) noexcept = default;

std::span<const gpu::Float3x4> Pose::joints() const noexcept {
    return data_->joints;
}

struct AnimationSet::Data {
    struct Clip {
        std::string name;
        ozz::animation::Animation animation;
        std::vector<ClipEvent> events;
        std::vector<GroundMotion> root;
    };

    /// The local transforms of `clip` at `seconds`.
    void sample(std::uint32_t clip, double seconds, bool loop,
                ozz::animation::SamplingJob::Context& context,
                std::vector<ozz::math::SoaTransform>& out) const;

    ozz::animation::Skeleton skeleton;
    std::vector<Skin> skins;
    std::vector<Clip> clips;
    IkRig ik;
};

AnimationSet::AnimationSet() : data_(std::make_unique<Data>()) {}
AnimationSet::~AnimationSet() = default;
AnimationSet::AnimationSet(AnimationSet&&) noexcept = default;
AnimationSet& AnimationSet::operator=(AnimationSet&&) noexcept = default;

std::vector<std::byte> writeAnimationSet(const AnimationSource& source) {
    BinaryWriter out;
    out.u32(kMagic);
    out.u32(kVersion);
    writeStream(out, source.skeleton);
    out.u32(static_cast<std::uint32_t>(source.skins.size()));
    for (const Skin& skin : source.skins) {
        KAGAMI_ASSERT(skin.joints.size() == skin.inverseBind.size(), "one matrix per joint");
        out.u32(static_cast<std::uint32_t>(skin.joints.size()));
        for (std::size_t i = 0; i < skin.joints.size(); ++i) {
            out.u32(skin.joints[i]);
            for (const gpu::Float4& row : skin.inverseBind[i].rows) {
                for (const float value : {row.x, row.y, row.z, row.w}) {
                    out.f32(value);
                }
            }
        }
    }
    out.u32(static_cast<std::uint32_t>(source.clips.size()));
    for (const AnimationSource::Clip& clip : source.clips) {
        out.string(clip.name);
        writeStream(out, clip.stream);
        out.u32(static_cast<std::uint32_t>(clip.events.size()));
        for (const ClipEvent& event : clip.events) {
            out.f32(event.seconds);
            out.string(event.name);
        }
        out.u32(static_cast<std::uint32_t>(clip.root.size()));
        for (const GroundMotion& key : clip.root) {
            for (const double value : {key.x, key.z, key.yaw}) {
                out.f64(value);
            }
        }
    }
    out.u32(source.ik.hips);
    out.u32(static_cast<std::uint32_t>(source.ik.chains.size()));
    for (const IkChain& chain : source.ik.chains) {
        out.string(chain.name);
        for (const std::uint16_t joint : chain.joints) {
            out.u32(joint);
        }
        for (const float value : {chain.pole.x, chain.pole.y, chain.pole.z}) {
            out.f32(value);
        }
        out.u32(chain.foot ? 1 : 0);
        out.f32(chain.foot.value_or(0.0F));
    }
    return out.take();
}

Result<AnimationSet> AnimationSet::load(std::span<const std::byte> bytes) {
    BinaryReader in(bytes);
    const std::uint32_t magic = in.u32();
    const std::uint32_t version = in.u32();
    if (magic != kMagic || version != kVersion) {
        return makeError(ErrorCode::InvalidArgument,
                         "not a .kanim of this cooker version (re-cook the source)");
    }
    AnimationSet set;
    Data& data = *set.data_;
    bool valid = loadArchive(in.bytes(in.u32()), data.skeleton) && data.skeleton.num_joints() > 0;
    const int joints = data.skeleton.num_joints();
    const std::uint32_t skinCount = in.u32();
    for (std::uint32_t i = 0; valid && in.ok() && i < skinCount; ++i) {
        data.skins.push_back(readSkin(in));
        const Skin& skin = data.skins.back();
        valid = !skin.joints.empty() &&
                std::ranges::all_of(skin.joints, [joints](int joint) { return joint < joints; });
    }
    const std::uint32_t clipCount = in.u32();
    for (std::uint32_t i = 0; valid && in.ok() && i < clipCount; ++i) {
        Data::Clip& clip = data.clips.emplace_back();
        clip.name = in.string();
        valid = loadArchive(in.bytes(in.u32()), clip.animation) &&
                clip.animation.num_tracks() == joints && clip.animation.duration() > 0.0F;
        const std::uint32_t events = in.u32();
        for (std::uint32_t k = 0; in.ok() && k < events; ++k) {
            const float seconds = in.f32();
            clip.events.push_back({.seconds = seconds, .name = std::string(in.string())});
        }
        const std::uint32_t keys = in.u32();
        for (std::uint32_t k = 0; in.ok() && k < keys; ++k) {
            GroundMotion& key = clip.root.emplace_back();
            key.x = in.f64();
            key.z = in.f64();
            key.yaw = in.f64();
        }
        valid = valid && clip.root.size() != 1;
    }
    data.ik = readIk(in, static_cast<std::uint32_t>(std::max(joints, 0)));
    if (!valid || !in.ok() || in.remaining() != 0) {
        return makeError(ErrorCode::InvalidArgument, "corrupt .kanim");
    }
    return set;
}

std::uint32_t AnimationSet::jointCount() const noexcept {
    return static_cast<std::uint32_t>(data_->skeleton.num_joints());
}

std::span<const Skin> AnimationSet::skins() const noexcept {
    return data_->skins;
}

std::uint32_t AnimationSet::clipCount() const noexcept {
    return static_cast<std::uint32_t>(data_->clips.size());
}

std::string_view AnimationSet::clipName(std::uint32_t clip) const {
    return data_->clips[clip].name;
}

float AnimationSet::clipDuration(std::uint32_t clip) const {
    return data_->clips[clip].animation.duration();
}

std::optional<std::uint32_t> AnimationSet::findClip(std::string_view name) const {
    const auto it = std::ranges::find(data_->clips, name, &Data::Clip::name);
    if (it == data_->clips.end()) {
        return std::nullopt;
    }
    return static_cast<std::uint32_t>(it - data_->clips.begin());
}

GroundMotion then(const GroundMotion& a, const GroundMotion& b) noexcept {
    const double c = std::cos(a.yaw);
    const double s = std::sin(a.yaw);
    return {
        .x = a.x + (c * b.x) + (s * b.z), .z = a.z - (s * b.x) + (c * b.z), .yaw = a.yaw + b.yaw};
}

namespace {

/// The motion that undoes `motion`.
[[nodiscard]] GroundMotion inverseOf(const GroundMotion& motion) {
    GroundMotion out = then({.yaw = -motion.yaw}, {.x = -motion.x, .z = -motion.z});
    out.yaw = -motion.yaw;
    return out;
}

/// `keys`, evenly spaced over a clip, at the share `ratio` of it.
[[nodiscard]] GroundMotion at(std::span<const GroundMotion> keys, double ratio) {
    const double place = std::clamp(ratio, 0.0, 1.0) * static_cast<double>(keys.size() - 1);
    const std::size_t index = std::min(static_cast<std::size_t>(place), keys.size() - 2);
    const double t = place - static_cast<double>(index);
    const GroundMotion& a = keys[index];
    const GroundMotion& b = keys[index + 1];
    return {.x = std::lerp(a.x, b.x, t),
            .z = std::lerp(a.z, b.z, t),
            .yaw = std::lerp(a.yaw, b.yaw, t)};
}

} // namespace

bool AnimationSet::hasRootMotion(std::uint32_t clip) const {
    return !data_->clips[clip].root.empty();
}

GroundMotion AnimationSet::rootMotion(std::uint32_t clip, double from, double to, bool loop) const {
    const std::span<const GroundMotion> keys = data_->clips[clip].root;
    if (keys.empty() || from == to) {
        return {};
    }
    const auto duration = static_cast<double>(clipDuration(clip));
    const double first = std::min(from, to) / duration;
    const double last = std::max(from, to) / duration;
    GroundMotion out;
    if (loop) {
        const auto loops = static_cast<std::int64_t>(std::floor(last) - std::floor(first));
        out = inverseOf(at(keys, first - std::floor(first)));
        for (std::int64_t i = 0; i < loops; ++i) {
            out = then(out, keys.back());
        }
        out = then(out, at(keys, last - std::floor(last)));
    } else {
        out = then(inverseOf(at(keys, first)), at(keys, last));
    }
    return from < to ? out : inverseOf(out);
}

void AnimationSet::passedEvents(std::uint32_t clip, double from, double to, bool loop,
                                std::vector<std::string_view>& out) const {
    const std::span<const ClipEvent> events = data_->clips[clip].events;
    if (events.empty() || from == to) {
        return;
    }
    const auto duration = static_cast<double>(clipDuration(clip));
    const double low = std::min(from, to);
    const double high = std::max(from, to);
    const auto first = loop ? static_cast<std::int64_t>(std::floor(low / duration)) - 1 : 0;
    const auto last = loop ? static_cast<std::int64_t>(std::floor(high / duration)) + 1 : 0;
    const std::size_t before = out.size();
    for (std::int64_t cycle = first; cycle <= last; ++cycle) {
        for (const ClipEvent& event : events) {
            const double time =
                (static_cast<double>(cycle) * duration) + static_cast<double>(event.seconds);
            if (from < to ? time >= low && time < high : time > low && time <= high) {
                out.emplace_back(event.name);
            }
        }
    }
    if (to < from) {
        std::ranges::reverse(std::span(out).subspan(before));
    }
}

void AnimationSet::Data::sample(std::uint32_t clip, double seconds, bool loop,
                                ozz::animation::SamplingJob::Context& context,
                                std::vector<ozz::math::SoaTransform>& out) const {
    const ozz::animation::Animation& animation = clips[clip].animation;
    out.resize(static_cast<std::size_t>(skeleton.num_soa_joints()));
    if (context.max_tracks() < skeleton.num_joints()) {
        context.Resize(skeleton.num_joints());
    }
    // The context caches the keys around the last sample and tells clips apart by address only.
    // Starting empty costs a seek, bounded by the key snapshots in the clip, and keeps the pose
    // independent of what was evaluated before.
    context.Invalidate();
    const double cycles = seconds / static_cast<double>(animation.duration());
    ozz::animation::SamplingJob job;
    job.ratio =
        static_cast<float>(loop ? cycles - std::floor(cycles) : std::clamp(cycles, 0.0, 1.0));
    job.animation = &animation;
    job.context = &context;
    job.output = ozz::make_span(out);
    const bool ran = job.Run();
    KAGAMI_ASSERT(ran, "the buffers have the size of the skeleton");
}

void AnimationSet::evaluate(std::uint32_t clip, double seconds, bool loop, Pose& pose) const {
    Pose::Data& work = *pose.data_;
    data_->sample(clip, seconds, loop, work.context, work.locals);
    work.toModel(data_->skeleton, ozz::make_span(std::as_const(work.locals)));
}

void AnimationSet::blend(std::span<const ClipSample> samples, Pose& pose) const {
    Pose::Data& work = *pose.data_;
    const auto rest = data_->skeleton.joint_rest_poses();
    work.samples.resize(std::max(work.samples.size(), samples.size()));
    std::vector<ozz::animation::BlendingJob::Layer> layers(samples.size());
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const ClipSample& sample = samples[i];
        layers[i].weight = sample.weight;
        layers[i].transform = rest;
        if (sample.clip) {
            data_->sample(*sample.clip, sample.seconds, sample.loop, work.context, work.samples[i]);
            layers[i].transform = ozz::make_span(std::as_const(work.samples[i]));
        }
    }
    work.locals.resize(static_cast<std::size_t>(data_->skeleton.num_soa_joints()));
    ozz::animation::BlendingJob job;
    job.layers = ozz::make_span(std::as_const(layers));
    job.rest_pose = rest;
    job.output = ozz::make_span(work.locals);
    const bool ran = job.Run();
    KAGAMI_ASSERT(ran, "the buffers have the size of the skeleton");
    work.toModel(data_->skeleton, ozz::make_span(std::as_const(work.locals)));
}

void AnimationSet::rest(Pose& pose) const {
    pose.data_->toModel(data_->skeleton, data_->skeleton.joint_rest_poses());
}

const IkRig& AnimationSet::ik() const noexcept {
    return data_->ik;
}

JointTree AnimationSet::treeOf(Pose& pose) const {
    KAGAMI_ASSERT(pose.data_->joints.size() == jointCount(), "a pose of this set");
    const auto parents = data_->skeleton.joint_parents();
    return {.joints = pose.data_->joints, .parents = {parents.data(), parents.size()}};
}

void AnimationSet::skinMatrices(std::uint32_t skin, const Pose& pose,
                                std::span<gpu::Float3x4> out) const {
    const Skin& source = data_->skins[skin];
    const std::span<const gpu::Float3x4> joints = pose.joints();
    KAGAMI_ASSERT(out.size() == source.joints.size() && joints.size() == jointCount(),
                  "a palette entry per skin joint, and a pose of this set");
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = multiply(joints[source.joints[i]], source.inverseBind[i]);
    }
}

} // namespace kagami::animation
