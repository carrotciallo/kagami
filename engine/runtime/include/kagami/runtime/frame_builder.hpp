// SPDX-License-Identifier: Apache-2.0
#pragma once

// Bridges the world's interpolated render state to a renderer::FrameDesc: one instance per
// asset part, light records plus visible proxies for rect lights, last-rendered placements for
// motion vectors, the poses of animated models (docs/animation.md §5), history resets whenever the
// world revision changes (Charter §21.2), and the cosmetic particles of ParticleEmitter entities
// (docs/rendering.md §9.3).

#include <kagami/animation/animation_set.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/random.hpp>
#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>
#include <kagami/runtime/world.hpp>

#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace kagami::runtime {

[[nodiscard]] renderer::CameraDesc cameraOf(const Camera& camera);

class FrameBuilder {
public:
    /// Uploads the rect-light proxy panel.
    [[nodiscard]] static Result<FrameBuilder> create(renderer::Renderer& renderer);

    /// Invalidates motion and accumulation history after an asset replacement.
    void invalidateHistory() noexcept {
        revision_.reset();
        previousCamera_.reset();
    }

    /// The edits since the last build() moved or changed things that stay the same, as a drag in an
    /// editor does: the next frame keeps its history and shows them as motion.
    void keepHistory() noexcept { continuous_ = true; }

    /// Builds the next frame. The returned spans stay valid until the next build() call. Makes
    /// resident what an entity names and `assets` does not have yet, like the model of a prefab
    /// that a script just spawned.
    [[nodiscard]] Result<renderer::FrameDesc> build(const World& world, AssetLibrary& assets,
                                                    renderer::Renderer& renderer);
    /// Removes the materials made for entities, which hold on to images of the library: before
    /// AssetLibrary::unload(). The next build() makes them again.
    void releaseMaterials(renderer::Renderer& renderer);

private:
    explicit FrameBuilder(renderer::MeshId panel) noexcept : panel_(panel) {}
    [[nodiscard]] Result<renderer::MaterialId> proxyMaterial(std::uint64_t key, const Light& light,
                                                             renderer::Renderer& renderer);
    [[nodiscard]] Result<void> addLight(Entity entity, const Light& light,
                                        const renderer::Placement& current,
                                        const renderer::Placement& previous, AssetLibrary& assets,
                                        renderer::Renderer& renderer);
    /// Appends `decal` at `placement` to decals_, with its material created or updated in place.
    [[nodiscard]] Result<void> addDecal(Entity entity, const Decal& decal,
                                        const renderer::Placement& placement, AssetLibrary& assets,
                                        renderer::Renderer& renderer);
    /// Appends `mirror` on the first part of the entity's model that can hold it; the parts are the
    /// instances from `firstPart` on.
    [[nodiscard]] Result<void> addMirror(Entity entity, const Mirror& mirror, std::size_t firstPart,
                                         const renderer::Renderer& renderer);
    /// Appends the parts of the entity's model, with its poses when it has a skeleton.
    [[nodiscard]] Result<void> addModel(const World& world, Entity entity, const Model& model,
                                        const renderer::Placement& current,
                                        const renderer::Placement& previous, AssetLibrary& assets,
                                        renderer::Renderer& renderer);
    /// Appends the entity's model and mirror, if it has them.
    [[nodiscard]] Result<void> addParts(const World& world, Entity entity,
                                        const renderer::Placement& current,
                                        const renderer::Placement& previous, AssetLibrary& assets,
                                        renderer::Renderer& renderer);
    /// Puts what the entity plays from `set` into pose_; returns a clip that `set` lacks, if any.
    std::optional<std::string_view> evaluatePose(const World& world, Entity entity,
                                                 const animation::AnimationSet& set);
    /// Puts the feet of pose_ on the ground when the entity has a FootIk.
    void moveFeet(const World& world, Entity entity, const renderer::Placement& placement,
                  const animation::AnimationSet& set);
    /// Pulls the limbs of pose_ to the IkTargets for the entity; returns a chain that `set` lacks,
    /// if any.
    std::optional<std::string_view> moveLimbs(Entity entity, const renderer::Placement& placement,
                                              const animation::AnimationSet& set);
    /// Appends one pose per skin of `asset`, drawn at `placement`, to poses_ and returns the index
    /// of the first.
    [[nodiscard]] std::uint32_t addPoses(const World& world, Entity entity,
                                         const renderer::Placement& placement, const Asset& asset);
    /// An entity of a frame, for the motion vectors of the next one.
    struct Rendered {
        std::uint64_t entity = 0; ///< Packed handle.
        renderer::Placement placement;
        std::uint32_t teleports = 0; ///< PreviousTransform::teleports.
    };
    /// Where the entity was in the last frame; where it is when it was not there, or teleported
    /// without keepHistory().
    [[nodiscard]] renderer::Placement previousOf(const Rendered& current) const;
    /// Appends the copies of every Flurry at `time`, the simulation time.
    [[nodiscard]] Result<void> addFlurries(const World& world, double time, AssetLibrary& assets,
                                           renderer::Renderer& renderer);
    /// Fills emitters_ bindings: every emitter entity with its resolved texture. Runs before
    /// build changes any history, so a failed build leaves the next one unaffected.
    [[nodiscard]] Result<void> resolveEmitters(const World& world, AssetLibrary& assets,
                                               renderer::Renderer& renderer);
    /// Advances every resolved emitter's particles by `dt` seconds and fills particles_.
    /// Returns the simulation time since the last build, 0 after a restart.
    double addParticles(const World& world, bool restart);

    renderer::MeshId panel_;
    std::vector<renderer::InstanceDesc> instances_;
    std::vector<renderer::LightDesc> lights_;
    std::vector<Rendered> rendered_; ///< The last frame, sorted by entity.
    std::vector<Rendered> next_;
    std::optional<renderer::CameraDesc> previousCamera_;
    std::uint32_t viewCuts_ = 0; ///< CameraView::cuts of the last frame.
    struct ProxyMaterial {
        renderer::MaterialId id;
        std::array<float, 3> emission{};
        bool seen = false; ///< Used by the build in progress.
    };
    /// One rect-light proxy material per light entity, updated in place when emission changes.
    std::map<std::uint64_t, ProxyMaterial> proxyMaterials_;
    /// What a decal material is built from; a change updates the material in place.
    struct DecalLook {
        std::array<float, 4> color{};
        float roughness = 0.0F;
        float metallic = 0.0F;
        renderer::ImageId texture;
        renderer::ImageId normal;
        bool operator==(const DecalLook&) const = default;
    };
    struct DecalMaterial {
        renderer::MaterialId id;
        DecalLook look;
        bool seen = false; ///< Used by the build in progress.
    };
    /// One material per decal entity (docs/rendering.md §14).
    std::map<std::uint64_t, DecalMaterial> decalMaterials_;
    std::vector<renderer::DecalDesc> decals_;
    std::vector<renderer::MirrorDesc> mirrors_;
    std::vector<renderer::FogVolumeDesc> fogVolumes_;
    std::optional<std::uint64_t> revision_;
    bool continuous_ = false; ///< See keepHistory().
    struct Skeleton {
        /// The skin matrices of the frame before and of the one that build() makes: those of all
        /// skins of the model, one after another.
        std::vector<gpu::Float3x4> previous;
        std::vector<gpu::Float3x4> current;
        std::string unknownClip;  ///< Already reported.
        std::string unknownChain; ///< Already reported.
        bool seen = false;        ///< Used by the build in progress.
        bool returned = false;    ///< `current` belongs to a returned frame.
    };
    /// Per animated entity (packed handle).
    std::map<std::uint64_t, Skeleton> skeletons_;
    std::vector<renderer::PoseDesc> poses_;
    animation::Pose pose_;
    std::vector<animation::ClipSample> samples_;
    std::vector<animation::Foothold> footholds_;
    struct LimbTarget {
        std::uint32_t entity = 0; ///< Index of the one with the IkTarget.
        IkTarget target;
        Vec3d position; ///< In the world.
    };
    std::vector<LimbTarget> limbTargets_; ///< Of the build in progress, in entity order.
    struct Particle {
        Vec3d position;
        Vec3 velocity;
        float age = 0.0F; ///< Seconds.
        float rotation = 0.0F;
    };
    struct EmitterState {
        std::vector<Particle> particles;
        Pcg32 random;
        double carry = 0.0; ///< Fraction of the next particle accrued.
        bool seen = false;
    };
    /// Per emitter entity (packed handle); cleared whenever the world revision changes.
    std::map<std::uint64_t, EmitterState> emitters_;
    std::vector<std::pair<Entity, renderer::ImageId>> emitterBindings_;
    std::vector<renderer::ParticleDesc> particles_;
    /// Simulation time of the last build, seconds.
    std::optional<double> particleTime_;
    std::uint32_t frameIndex_ = 0;
};

} // namespace kagami::runtime
