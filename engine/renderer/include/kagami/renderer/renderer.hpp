// SPDX-License-Identifier: Apache-2.0
#pragma once

// Mirror-0 renderer (docs/prototype.md §3.2, Charter §9–§13): mesh-shaded Visibility Buffer,
// compute material resolve, inline-RayQuery direct lighting and one-bounce diffuse GI, temporal
// accumulation, ACES 2.0 output in SDR or HDR10. Every pass is recorded through the render graph.
//
// Frame protocol (render thread): rhi::Device::beginFrame(), optionally acquire a swapchain
// image, renderFrame(), then rhi::Device::present() when presenting. Resources added with
// addMesh()/addImage() are uploaded by the next renderFrame().

#include <kagami/core/color.hpp>
#include <kagami/core/error.hpp>
#include <kagami/core/handle.hpp>
#include <kagami/core/math.hpp>
#include <kagami/render_graph/render_graph.hpp>
#include <kagami/renderer/acoustics.hpp>
#include <kagami/rhi/device.hpp>
#include <kagami/rhi/types.hpp>
#include <kagami/shader_lib/scene.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace kagami::renderer {

struct MeshTag;
struct ImageTag;
struct MaterialTag;
using MeshId = Handle<MeshTag>;
using ImageId = Handle<ImageTag>;
using MaterialId = Handle<MaterialTag>;

/// Screen-plane resolution of the real-time froxel fog volume.
enum class FogGrid : std::uint8_t { High, Medium, Ultra };

struct RendererDesc {
    /// Directory holding the compiled shaders/ modules (<name>.spv).
    std::string_view shaderDirectory;
    FogGrid fogGrid =
        FogGrid::High; ///< High: 160x90; Medium: 80x45; Ultra: 320x180. All use 64 slices.
};

/// A reduced triangle list for ray tracing (docs/geometry.md §3.2), indexing MeshData::vertices.
struct BlasLodData {
    std::span<const std::uint32_t> indices;
    float error = 0.0F; ///< Absolute object-space distance from the full mesh, meters.
};

/// Elements that the streamed fine page of a mesh (docs/geometry.md §3.3) appends to each stream
/// of its MeshData. The page's bytes hold the streams in this order, tightly packed.
struct FinePage {
    std::uint32_t vertices = 0;
    std::uint32_t meshletVertices = 0;
    std::uint32_t meshletTriangles = 0;
    std::uint32_t indices = 0;         ///< The whole LOD0 list.
    std::uint32_t blasLod1Indices = 0; ///< The whole BLAS LOD1 list.
    /// Object-space box around every vertex: the given ones need not span the mesh.
    Vec3 boundsMin;
    Vec3 boundsMax;
};

/// Triangle list in object space (glTF conventions: counter-clockwise front faces) with its
/// prebuilt meshlets (runtime::buildMeshlets; cooked meshes carry them).
struct MeshData {
    std::span<const gpu::MeshVertex> vertices;
    std::span<const std::uint32_t> indices;
    std::span<const gpu::Meshlet> meshlets;
    std::span<const std::uint32_t> meshletVertices;  ///< Mesh vertex index per meshlet vertex.
    std::span<const std::uint32_t> meshletTriangles; ///< u8x3 local triangles, one per uint32.
    /// Cluster LOD hierarchy (docs/geometry.md §3.1): one record per meshlet, meshlets sorted by
    /// level. Empty: every meshlet is level 0.
    std::span<const gpu::ClusterLod> clusterLods;
    /// With clusterLods: the first meshlet of each level, then the meshlet count (trailing
    /// entries of unused levels repeat it, as cooked::MeshHeader::levelBegin does).
    std::span<const std::uint32_t> levelBegin;
    /// BLAS LOD1 onwards, at most gpu::kBlasLods - 1, each coarser than the one before. Their
    /// BLAS are built on first use by the TLAS residency (docs/geometry.md §5.1).
    std::span<const BlasLodData> blasLods;
    std::string_view name;
    /// Set: only the coarse page is given, and the fine page streams through residencyRequests()
    /// (docs/geometry.md §6.2). `indices` and BLAS LOD1's list are then empty, `meshlets` and
    /// `clusterLods` still describe every cluster, and all three coarser BLAS LODs exist. A
    /// cluster is in the coarse page when its triangleOffset is below meshletTriangles.size().
    /// Instances of such a mesh cannot have an emissive material.
    std::optional<FinePage> finePage;
    /// Set: a skinned mesh (docs/animation.md §4), one influence per vertex. `vertices`, the
    /// meshlet bounds and the cones are those of the bind pose, and every instance names a pose.
    /// Such a mesh has level-0 clusters only, no BLAS LODs and no fine page.
    std::span<const gpu::SkinInfluence> influences;
    /// Retain CPU geometry until the first emissive use; false promises no emissive instances
    /// until enableMeshEmission() supplies the original geometry. Streamed meshes cannot emit.
    bool mayEmit = true;
};

/// A prebuilt mip chain, largest level first, each level tightly packed (4x4 blocks for
/// block-compressed formats, as cooked KTX2 levels store them). Color images use an sRGB format
/// (Rec.709 primaries, Charter §11.1); data images a UNORM one.
struct ImageData {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    rhi::Format format = rhi::Format::Bc7Srgb;
    /// The smallest levels of the chain, the largest of them first.
    std::span<const std::vector<std::byte>> mips;
    std::string_view name;
    /// Levels of the full chain; 0 means mips.size(). More than that streams the image
    /// (docs/geometry.md §6.3): `mips` must hold at least the mip tail (every level of 128 x 128
    /// or smaller), and the larger levels arrive through residencyRequests().
    std::uint32_t mipLevels = 0;
};

/// One target RGBA8 texture unpacked on the GPU from a TSNC neural texture set.
struct NeuralTextureMapDesc {
    std::uint32_t channelOffset = 0;              ///< First MLP output channel [0, 15].
    std::uint32_t channelCount = 3;               ///< Channels consumed [1, 4].
    rhi::Format format = rhi::Format::Rgba8Unorm; ///< Rgba8Unorm (data) or Rgba8Srgb (color).
    bool reconstructNormalZ = false; ///< 2-ch XY normal Z-reconstruct and unit-normal mipgen.
    bool linearToSrgb = false;       ///< Apply sRGB OETF to MLP output before RGBA8 pack.
    std::string_view name;
};

/// One hardware BC1_RGB_UNORM latent plane of a TSNC neural texture set.
struct NeuralLatentPlane {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    /// Tightly packed 4x4 BC1 blocks: (width / 4) * (height / 4) * 8 bytes.
    std::span<const std::byte> bc1Bytes;
};

/// A compressed TSNC neural texture set decoded on the GPU into standard ImageIds with full
/// mip chains before the next frame's first shader read.
struct NeuralTextureSetDesc {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t channelCount = 0;
    std::span<const NeuralLatentPlane> latents; ///< 1..5 BC1_RGB_UNORM planes.
    std::span<const std::uint16_t> weightsFp16; ///< Exactly gpu::kTsncWeightCount FP16 values.
    std::span<const NeuralTextureMapDesc> maps; ///< 1..4 output images to unpack.
    std::string_view name;
};

/// A level of a streamed image that the renderer wants loaded.
struct ImageMip {
    ImageId image;
    std::uint32_t mip = 0;   ///< Level of the full chain.
    std::uint64_t bytes = 0; ///< Tightly packed size of the level, as ImageData::mips holds it.
    friend bool operator==(const ImageMip&, const ImageMip&) = default;
};
/// The fine page of a streamed mesh (MeshData::finePage) that the renderer wants loaded.
struct MeshPage {
    MeshId mesh;
    std::uint64_t bytes = 0;
    friend bool operator==(const MeshPage&, const MeshPage&) = default;
};
/// What the renderer wants loaded (docs/geometry.md §7.2).
using ResidencyRequest = std::variant<MeshPage, ImageMip>;
[[nodiscard]] inline std::uint64_t bytesOf(const ResidencyRequest& request) {
    return std::visit([](const auto& r) { return r.bytes; }, request);
}

/// glTF metallic-roughness. Colors are linear Rec.709 like glTF; emissive is in nits per unit
/// texel (emissiveFactor * emissiveStrength, Charter §4).
enum class AlphaMode : std::uint8_t { Opaque, Mask, Blend };

/// Stylized shading of the key light (LightDesc::toonKey), with the parameters of MToon 1.0
/// (docs/rfc/0003-stylized-lighting.md §3.3). Colors are linear Rec.709.
struct ToonGeneric {};

/// A shadow painted as a signed distance field: a texel is lit while the key light, seen from above
/// in the instance's frame (the face looks along +Z), is within acos(1 - 2 R) of the face's
/// direction. The texture holds R for a light on the character's left (+X) and is read at 1 - u for
/// one on the right; G is its weight against N.L.
struct ToonFace {
    ImageId sdf; ///< Required.
};

/// Two highlights along the strands, which run along the texture's v axis (vertex tangents).
struct ToonHair {
    struct Highlight {
        std::array<float, 3> color{0.0F, 0.0F, 0.0F};
        float shift = 0.0F;      ///< Tilt of the strand; > 0 moves the highlight towards v = 0.
        float exponent = 100.0F; ///< >= 1.
    };
    Highlight primary;
    Highlight secondary;
    ImageId shiftImage; ///< R: added to both shifts as (R - 0.5) * shiftImageScale.
    float shiftImageScale = 1.0F;
};

using ToonModel = std::variant<ToonGeneric, ToonFace, ToonHair>;

struct ToonDesc {
    ToonModel model;
    std::array<float, 3> shadeColor{0.0F, 0.0F, 0.0F}; ///< Color of the shaded side.
    float shadingShift = 0.0F;                         ///< Moves the lit/shade boundary, [-1, 1].
    float shadingToony = 0.9F;                         ///< Hardness of the boundary, [0, 1].
    float shadingShiftTextureScale = 1.0F;
    std::array<float, 3> rimColor{0.0F, 0.0F, 0.0F};
    /// Share of the rim that follows the lit factor; the rest follows the key light alone.
    float rimLightingMix = 1.0F;
    float rimFresnelPower = 5.0F; ///< >= 0.
    float rimLift = 0.0F;
    ImageId shadeMultiply;       ///< RGB: shade color multiplier (sRGB).
    ImageId shadingShiftImage;   ///< R: shading shift, times shadingShiftTextureScale.
    ImageId rimMultiply;         ///< RGB: rim multiplier (sRGB).
    ImageId shadowMask;          ///< R: painted shadow, 0 forces the shade color.
    float shadowStrength = 1.0F; ///< Share of the key light that a cast shadow takes away, [0, 1].
    /// Scale of the material's specular response to the key light, >= 0. ToonHair does not use it:
    /// it has its own highlights.
    float specularStrength = 1.0F;
    float specularToony =
        0.0F; ///< Hardness of the highlight's edge, [0, 1]; 0 is the physical one.
    /// A line inside an edge of the surface; `width` is in pixels of a 1080-line image, 0 is none.
    struct Line {
        float width = 0.0F;
        std::array<float, 3> color{0.0F, 0.0F, 0.0F};
    };
    /// On the edges towards whatever lies behind; `color` multiplies the surface's own, width <= 4.
    Line outline;
    /// Light of the key light on edges towards it with nothing close behind them, width <= 16.
    Line depthRim;
    /// How much the surface covers Hair right in front of it, [0, 1]: brows and lashes.
    float throughHair = 0.0F;
};

/// Meters: the limits of MaterialDesc::waveLength.
inline constexpr float kMinWaveLength = 0.01F;
inline constexpr float kMaxWaveLength = 100.0F;

struct MaterialDesc {
    std::array<float, 4> baseColorFactor{1.0F, 1.0F, 1.0F, 1.0F};
    std::array<float, 3> emissive{0.0F, 0.0F, 0.0F};
    float metallic = 1.0F;
    float roughness = 1.0F;
    float normalScale = 1.0F;
    float specular = 1.0F; ///< KHR_materials_specular specularFactor (0: Lambertian only).
    ImageId baseColor;
    ImageId normal;
    ImageId metalRough;
    ImageId emissiveImage;
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5F;
    bool doubleSided = false;
    // Extension values (glTF defaults); colors are linear Rec.709 like their source.
    std::array<float, 3> specularColor{1.0F, 1.0F, 1.0F};
    float ior = 1.5F;
    float transmission = 0.0F;
    float thickness = 0.0F;           ///< 0 is thin-walled.
    float attenuationDistance = 0.0F; ///< Meters; 0 encodes +infinity.
    std::array<float, 3> attenuationColor{1.0F, 1.0F, 1.0F};
    float dispersion = 0.0F; ///< 20 / Abbe number.
    ImageId transmissionImage;
    ImageId thicknessImage;
    // Layered lobes (docs/rendering.md §3.1); each is off at its glTF default.
    float clearcoat = 0.0F; ///< KHR_materials_clearcoat clearcoatFactor.
    float clearcoatRoughness = 0.0F;
    float clearcoatNormalScale = 1.0F;
    std::array<float, 3> sheenColor{0.0F, 0.0F, 0.0F}; ///< KHR_materials_sheen; black is off.
    float sheenRoughness = 0.0F;
    float anisotropyStrength = 0.0F; ///< KHR_materials_anisotropy.
    float anisotropyRotation = 0.0F; ///< Radians, from the tangent towards the bitangent.
    float iridescence = 0.0F;        ///< KHR_materials_iridescence iridescenceFactor.
    float iridescenceIor = 1.3F;
    float iridescenceThicknessMin = 100.0F; ///< Nanometers.
    float iridescenceThicknessMax = 400.0F; ///< Nanometers.
    float diffuseTransmission = 0.0F;       ///< KHR_materials_diffuse_transmission factor.
    std::array<float, 3> diffuseTransmissionColor{1.0F, 1.0F, 1.0F};
    ImageId clearcoatImage;                ///< R: clearcoat.
    ImageId clearcoatRoughnessImage;       ///< G: clearcoat roughness.
    ImageId clearcoatNormalImage;          ///< Tangent-space normal map of the coat.
    ImageId sheenColorImage;               ///< RGB: sheen color.
    ImageId sheenRoughnessImage;           ///< A: sheen roughness.
    ImageId anisotropyImage;               ///< RG: direction in tangent space, B: strength.
    ImageId iridescenceImage;              ///< R: iridescence.
    ImageId iridescenceThicknessImage;     ///< G: film thickness between min and max.
    ImageId diffuseTransmissionImage;      ///< A: diffuse transmission.
    ImageId diffuseTransmissionColorImage; ///< RGB: diffuse transmission color.
    /// Burley mean free path per channel in meters (docs/rendering.md §14). Nonzero on an opaque,
    /// non-blended material replaces its diffuse lobe with subsurface scattering.
    std::array<float, 3> subsurfaceRadius{0.0F, 0.0F, 0.0F};
    /// Waves on upward and downward faces that FrameDesc::time moves (docs/rendering.md §9.7): the
    /// RMS slope, in [0, 1] (0 disables them), and the length of the longest in meters, in
    /// [kMinWaveLength, kMaxWaveLength].
    float waveSlope = 0.0F;
    float waveLength = 0.5F;
    /// Shades the primary view's key light with a toon model (docs/rendering.md §4.6). Opaque and
    /// cutout materials only, without subsurface scattering; rays and Converge frames see the
    /// physical material, and so does the primary view without a toon key light.
    std::optional<ToonDesc> toon;
    gpu::Acoustic acoustic = gpu::Acoustic::Auto; ///< docs/audio.md §7.
};

/// Absolute placement (Charter §4, §6.3): double position, unit quaternion, scale.
struct Placement {
    Vec3d position;
    Quat rotation;
    Vec3 scale{1.0F, 1.0F, 1.0F};

    friend constexpr bool operator==(const Placement&, const Placement&) = default;
};

/// The skin matrices of one skin at this frame's and last frame's pose, by the joint indices of
/// gpu::SkinInfluence: bind pose to object space, both of the same length.
struct PoseDesc {
    std::span<const gpu::Float3x4> current;
    std::span<const gpu::Float3x4> previous; ///< For motion vectors.
    /// Where the character's head points in object space, which the Face and Hair models shade in
    /// (docs/rendering.md §4.6). Neither may be zero.
    Vec3 headUp{0.0F, 1.0F, 0.0F};
    Vec3 headForward{0.0F, 0.0F, 1.0F};
};

inline constexpr std::uint32_t kNoPose = 0xFFFFFFFF;

struct InstanceDesc {
    MeshId mesh;
    MaterialId material;
    std::uint32_t entity = 0;
    Placement current;
    Placement previous;      ///< Last frame's placement, for motion vectors.
    bool lightProxy = false; ///< Visible surface of a rect light (see gpu::kInstanceLightProxy).
    /// The camera sees through it; it still blocks light and shows in reflections and indirect
    /// light.
    bool cameraHidden = false;
    /// Expected to stay where it is. Rays then find it in a structure shared with its neighbours
    /// (docs/geometry.md §5.3), which is faster in dense scenes. An instance that moves after all
    /// only costs the time to build that again without it.
    bool stationary = false;
    std::uint32_t pose = kNoPose; ///< FrameDesc::poses index; exactly the skinned meshes have one.
};

/// One camera-facing billboard (docs/rendering.md §9.3). Particles are cosmetic: they are lit like
/// a two-sided diffuse card, cast no shadows, are invisible to rays and have no reference.
struct ParticleDesc {
    Vec3d position;
    float size = 0.1F;                                  ///< Edge length, meters.
    float rotation = 0.0F;                              ///< Radians about the view axis.
    std::array<float, 4> color{1.0F, 1.0F, 1.0F, 1.0F}; ///< Linear Rec.2020 albedo; alpha: opacity.
    std::array<float, 3> emission{0.0F, 0.0F, 0.0F};    ///< Linear Rec.2020 nits.
    ImageId texture; ///< sRGB Rec.709 RGBA multiplying color and emission; null: a soft disk.
};

/// A projected decal (docs/rendering.md §14), applied wherever its material is evaluated: primary
/// surfaces, every ray hit and the reference. The box is the unit cube [-0.5, 0.5]^3 scaled by
/// placement.scale (meters); it projects along its local -Z onto the surfaces inside it, with u
/// along local +X and v along local -Y.
struct DecalDesc {
    Placement placement;
    /// Base color (alpha: opacity), metallic-roughness, normal and emissive textures and factors;
    /// the extended glTF lobes are ignored.
    MaterialId material;
    /// Radians from the projection axis up to which the decal is opaque; it fades linearly in
    /// cosine to 0 at pi / 2.
    float angleFade = 1.0F;
};

/// A flat mirror that throws the light of the directional lights onto other surfaces
/// (docs/rendering.md §4.7): a rectangle on an instance, in its object space, that reflects on the
/// side of cross(halfU, halfV). The material there is a smooth metal: metallic 1, roughness below
/// 0.035, and neither of them, nor the base color, from a texture.
struct MirrorDesc {
    std::uint32_t instance = 0; ///< FrameDesc::instances index.
    Vec3 center{0.0F, 0.0F, 0.5F};
    Vec3 halfU{0.5F, 0.0F, 0.0F}; ///< From the center to the middle of a side.
    Vec3 halfV{0.0F, 0.5F, 0.0F}; ///< To that of the next; both at right angles in the world.
};

enum class LightType : std::uint8_t { Directional, Spot, Rect };

/// Lights point along their local -Z (Charter §4 forward). Rect lights span local X/Y.
struct LightDesc {
    LightType type = LightType::Directional;
    Placement placement;                          ///< Scale is ignored.
    float intensity = 0.0F;                       ///< lx (directional), cd (spot), nits (rect).
    std::array<float, 3> color{1.0F, 1.0F, 1.0F}; ///< Linear Rec.2020; normalized to luminance 1.
    float innerConeAngle = 0.0F;                  ///< Spot, radians.
    float outerConeAngle = kPi;                   ///< Spot, radians; >= pi makes a point light.
    std::array<float, 2> size{1.0F, 1.0F};        ///< Rect width (X) and height (Y), meters.
    /// Spot: radius of the emitting sphere, meters; 0 is a point. Its surface radiance is
    /// I / (pi R^2), so `intensity` keeps its candela meaning (docs/rendering.md §3.4).
    float radius = 0.0F;
    /// Spot: an IES profile (docs/rendering.md §3.5), an R16F image of candela / peak with
    /// theta (from local -Z) down its rows and phi (from local +X towards +Y) across; it scales
    /// `intensity`, which stays the peak candela.
    ImageId profile;
    float profileSolidAngle = 0.0F; ///< Integral of the profile over the sphere, steradians.
    /// Spot with an outer cone below 90 degrees: an image projected across the outer cone
    /// (u along local +X, v along local -Y) that filters `color`.
    ImageId gobo;
    /// Directional: angular radius of its limb-darkened disk, radians (the sun: 0.004654); 0 is
    /// a delta light. `intensity` stays the illuminance at normal incidence.
    float angularRadius = 0.0F;
    /// Directional: the sun that lights the atmosphere (at most one per frame). In atmosphere
    /// mode its `intensity` is the top-of-atmosphere illuminance and the renderer attenuates it
    /// by the transmittance towards the camera.
    bool sun = false;
    /// Directional or spot: lights MaterialDesc::toon surfaces through their toon model, and every
    /// other surface as usual (at most one per frame).
    bool toonKey = false;
};

enum class EnvironmentMode : std::uint8_t {
    Uniform,    ///< Constant radiance in every direction (furnace tests).
    Atmosphere, ///< Physical sky lit by the `sun` light, with aerial perspective (§4.4).
    Map,        ///< An equirectangular image.
};

struct EnvironmentDesc {
    EnvironmentMode mode = EnvironmentMode::Uniform;
    std::array<float, 3> radiance{0.0F, 0.0F, 0.0F}; ///< Uniform mode, Rec.2020 nits.
    /// Map mode: linear Rec.709, +X in its center and +Z a quarter of its width to the right.
    ImageId map;
    ImageId table;         ///< Map mode: an Rgba32Float image of environmentTable().
    float scale = 1.0F;    ///< Map mode: nits of the image's unit, above 0.
    float rotation = 0.0F; ///< Map mode: about +Y, radians.
};

/// The texels that light sampling reads of an environment map: gpu::kEnvironmentTableWidth x
/// gpu::kEnvironmentTableHeight cells of the image, each the threshold and alias of an alias table
/// and the solid-angle pdf of the cell. A cell is drawn in proportion to its weight, usually its
/// mean luminance times its solid angle: at least 0, and above it wherever the filtered image is.
[[nodiscard]] std::vector<std::byte> environmentTable(std::span<const float> weights);

/// Exponential-height participating medium (docs/rendering.md §3.3): extinction
/// density * exp(-heightFalloff * y) per meter at world height y, grey. Converge frames trace it;
/// the real-time path ignores it until the froxel pass (§4.5). Callers validate the ranges.
struct FogDesc {
    float density = 0.0F;                          ///< 1/m at y = 0; 0 disables the fog.
    float heightFalloff = 0.0F;                    ///< 1/m; 0 is homogeneous.
    std::array<float, 3> albedo{1.0F, 1.0F, 1.0F}; ///< Scattering / extinction, Rec.2020.
    float g = 0.0F;                                ///< Henyey-Greenstein anisotropy in (-1, 1).
};

enum class FogVolumeShape : std::uint8_t { Box, Ellipsoid };

/// A local participating medium next to FogDesc's (docs/rendering.md §4.5): the unit cube
/// [-0.5, 0.5]^3 scaled by placement.scale (meters), or the ellipsoid in it. The height falloff
/// counts from its center. Where media overlap, they add up.
struct FogVolumeDesc {
    Placement placement;
    FogVolumeShape shape = FogVolumeShape::Box;
    FogDesc medium;
};

/// How the frame's exposure is chosen (docs/rendering.md §11).
enum class ExposureMode : std::uint8_t {
    Manual, ///< CameraDesc::ev100.
    /// Histogram auto-exposure: ev100 is only the starting value. The measured EV adapts over
    /// FrameDesc::deltaSeconds and snaps after resetHistory, both with kFramesInFlight frames of
    /// readback latency.
    Auto,
};

/// A thin lens focuses beyond its focal length only: with an `fNumber`, `focusDistance` is at least
/// this many times `focalLength`.
inline constexpr float kMinFocusRatio = 1.01F;

struct CameraDesc {
    Vec3d position;
    Quat rotation;
    float verticalFov = 1.0F; ///< Radians.
    float nearPlane = 0.05F;  ///< Meters (infinite reverse-Z, Charter §4).
    /// Meters the view is high. Above 0 the projection is orthographic (docs/orthographic.md):
    /// verticalFov, the lens and the vignette do not apply, and the view ends after 1 km.
    float orthographicHeight = 0.0F;
    float ev100 = 0.0F;
    ExposureMode exposure = ExposureMode::Manual;
    // Lens and shutter (docs/rendering.md §11); the defaults disable depth of field and motion
    // blur.
    float focalLength = 0.05F;    ///< Meters; with verticalFov it sets the sensor height.
    float fNumber = 0.0F;         ///< 0 is a pinhole: no depth of field.
    float focusDistance = 10.0F;  ///< Meters along the view axis; see kMinFocusRatio.
    float shutterAngle = 0.0F;    ///< Radians of the frame period, [0, 2pi]; 0: no motion blur.
    std::uint32_t bladeCount = 0; ///< 0 (round) or 3..16.
    std::array<float, 2> tiltShift{0.0F, 0.0F}; ///< Focus-plane pitch and yaw, radians.
    bool operator==(const CameraDesc&) const = default;
};

enum class Accumulation : std::uint8_t {
    Temporal, ///< The real-time path: demodulated signals through the denoiser (docs/rendering.md
              ///< §6).
    /// Unbiased 1/N mean of a static view through the reference path tracer (docs/rendering.md
    /// §3.3): the ground truth the real-time path is gated against. No filter.
    Converge,
    /// The real-time (Temporal) lighting averaged with an unbiased 1/N mean of a static view, with
    /// no spatial filter: what the R-DI and R-GI gates compare against Converge. Switching to it
    /// restarts the average but keeps the ReSTIR reservoirs, so warm-up frames run in Temporal.
    Mean,
};

enum class DebugView : std::uint8_t {
    Lit,
    InstanceIds,
    Solid,
    SolidEntity,
    FalseColor,
};

/// Whether this build includes the editor solid view (RFC 0006 §3.8); false in shipping builds.
[[nodiscard]] bool solidViewSupported() noexcept;

/// Sampling rate of GI (docs/rendering.md §5.2.1): one GI path per pixel, or one per 2 x 1 or
/// 2 x 2 cell of internal pixels at a pixel that rotates every frame, which gi_upsample then
/// reconnects at every pixel of the neighborhood. A quality tier (RFC 0002 direction 8):
/// Checkerboard and Quarter cut the GI trace cost to about 1/2 and 1/4 for a softer, noisier
/// indirect term.
enum class GiRate : std::uint8_t { Full, Checkerboard, Quarter };

/// Quality tiers (docs/rendering.md §12.1, RFC 0002 §5.1). Output resolution is native in every
/// tier; the tiers differ in per-signal sampling rates and budgets. FrameDesc keeps each setting
/// independent from renderer creation settings. Applications can apply the tier defaults below.
enum class QualityTier : std::uint8_t { Low, Medium, High, Ultra };

[[nodiscard]] constexpr GiRate qualityGiRate(QualityTier tier) noexcept {
    switch (tier) {
    case QualityTier::Low:
        return GiRate::Quarter;
    case QualityTier::Medium:
        return GiRate::Checkerboard;
    case QualityTier::High:
    case QualityTier::Ultra:
        return GiRate::Full;
    }
    return GiRate::Full; // Unreachable: GCC warns without a return after an exhaustive switch.
}

[[nodiscard]] constexpr FogGrid qualityFogGrid(QualityTier tier) noexcept {
    switch (tier) {
    case QualityTier::Low:
    case QualityTier::Medium:
        return FogGrid::Medium;
    case QualityTier::High:
        return FogGrid::High;
    case QualityTier::Ultra:
        return FogGrid::Ultra;
    }
    return FogGrid::High; // Unreachable: GCC warns without a return after an exhaustive switch.
}

/// Internal resolution equals the target extent, without jitter or upscaler.
struct NoUpscale {};
/// The temporal upscaler of Taau and FitMemory frames.
enum class Upscaler : std::uint8_t {
    Taau, ///< The engine's own (docs/rendering.md §7.2).
    Fsr3, ///< AMD FSR 3.1 (§7.4), on every GPU. No sharpening.
    Dlss, ///< NVIDIA DLSS (§7.5). Taau where Renderer::upscalerAvailable() says no.
    /// DLSS Ray Reconstruction (§7.6): denoises as well, in place of the engine denoiser. Taau
    /// where unavailable and for frames with Readback::Denoiser.
    DlssRr,
    /// AMD FSR 4 (§7.7), a neural upscaler for Radeon GPUs. Taau where unavailable.
    Fsr4,
    /// Intel XeSS (§7.8), a neural upscaler for GPUs of all vendors. Taau where unavailable.
    Xess,
    /// Open Image Denoise 3: denoises as well, like DlssRr, on GPUs of all vendors. Reads noise
    /// that is independent between pixels (GiRate::Full, no lighting grid). Taau where unavailable.
    Oidn,
};
/// Temporal upscaling (docs/rendering.md §7): jittered internal frames at `renderScale` per axis,
/// in [0.5, 1], rounded to a multiple of 8 px, upscaled to the target extent. Temporal accumulation
/// only; internal-resolution readbacks (Motion, Visibility, Depth) are unavailable.
/// With `frameBudgetMs`, dynamic resolution (§7.3) lowers the scale from `renderScale` (the
/// nominal, allocated scale) down to 0.5 to hold the frame's GPU time to the budget.
struct Taau {
    float renderScale = 1.0F;
    std::optional<float> frameBudgetMs;
    Upscaler upscaler = Upscaler::Taau;
};
/// NoUpscale while its targets fit the TransientTargets budget, else Taau at the highest scale that
/// does, in steps of 1/16 down to 0.5 (docs/rendering.md §7.3). A frame that runs out of memory
/// retries at the next scale before it submits anything; a new target extent starts at the scale
/// that the last extent's targets predict. Only Temporal frames without internal-resolution
/// readbacks scale. `frameBudgetMs` holds the frame time as in Taau, from the scale that fits
/// downwards; these frames always run the upscaler.
struct FitMemory {
    std::optional<float> frameBudgetMs;
    Upscaler upscaler = Upscaler::Taau;
};
using Upscaling = std::variant<NoUpscale, Taau, FitMemory>;

struct FrameDesc {
    CameraDesc camera;
    CameraDesc previousCamera;
    std::span<const InstanceDesc> instances;
    std::span<const PoseDesc> poses; ///< Several instances may share one.
    std::span<const LightDesc> lights;
    /// Drawn in Temporal and Mean frames only; Converge frames ignore them. At most
    /// rhi::kMaxMeshTaskGroupsX * gpu::kParticlesPerGroup.
    std::span<const ParticleDesc> particles;
    std::span<const DecalDesc> decals;   ///< At most gpu::kMaxDecals, applied in order.
    std::span<const MirrorDesc> mirrors; ///< At most gpu::kMaxMirrors.
    EnvironmentDesc environment;
    FogDesc fog;
    std::span<const FogVolumeDesc> fogVolumes; ///< At most gpu::kMaxFogVolumes.
    bool directLighting = true;
    bool indirectLighting = true;
    Accumulation accumulation = Accumulation::Temporal;
    bool resetHistory = false; ///< Scene, camera or light commit (Charter §21.2).
    DebugView view = DebugView::Lit;
    std::uint32_t frameIndex = 0; ///< Seeds per-pixel sampling.
    Upscaling upscaling = NoUpscale{};
    GiRate giRate = GiRate::Full; ///< Temporal and Mean frames; Converge frames ignore it.
    /// Edge of the block of internal pixels that shares one lit pixel, 1 to 4 (docs/rendering.md
    /// §6.4). Geometry, materials and TAAU keep every pixel. Frames that TAAU does not resolve, or
    /// that show toon surfaces, light every pixel.
    std::uint32_t lightingDivisor = 1;
    /// Ray-traced subsurface scattering (docs/rendering.md §14) on Temporal and Mean frames; the
    /// Low and Medium tiers turn it off and keep the Lambert lobe. Converge frames always trace it.
    bool subsurface = true;
    /// Ultra tier (docs/rendering.md §9.2): the translucent pass traces 4 refracted paths through
    /// rough transmission and 3 dispersed paths, one per channel, through dispersive glass.
    /// Converge frames always disperse.
    bool ultraTransmission = false;
    /// Two-phase Hi-Z occlusion culling of the VisBuffer draws (docs/geometry.md §4.2). It never
    /// changes the image; off draws every frustum-visible meshlet in one pass.
    bool occlusionCulling = true;
    /// Cluster LOD threshold in internal pixels (docs/geometry.md §4.3): the VisBuffer draws the
    /// coarsest clusters whose error projects to at most this. 0 draws level 0. Converge frames
    /// and the translucent prepass always draw level 0.
    float lodPixels = 0.5F;
    /// TLAS residency (docs/geometry.md §5.1): each instance's rays hit the coarsest BLAS LOD whose
    /// error projects to at most this many internal pixels at the instance's nearest distance, and
    /// instances whose bounding sphere subtends less than `rtDropAngle` radians leave the TLAS.
    /// Both depend on distance only, never on view direction. 0 keeps every instance at BLAS LOD0;
    /// Converge frames always do.
    float rtLodPixels = 2.0F;
    float rtDropAngle = 1.0F / 2048.0F; ///< 0 keeps every instance in the TLAS.
    /// Bloom intensity (docs/rendering.md §11): the share of the energy-conserving bloom image in
    /// the scene radiance before the DRT; 0 disables it, about 0.04 is typical.
    float bloom = 0.0F;
    /// Lens-flare ghost intensity (§11): the share of the four ghosts in the scene radiance, which
    /// they take their energy from; 0 disables them. Callers enable it on High and Ultra only.
    float flare = 0.0F;
    /// Vignette strength (§11): radiance times cos^(4 vignette) of the angle off the view axis;
    /// 0 disables it, 1 is the natural cos⁴ falloff of the field of view.
    float vignette = 0.0F;
    /// Aperture-diffraction starburst intensity (§11; 0 off): spikes from CameraDesc::bladeCount
    /// (a round aperture, 0 blades, has none).
    float glare = 0.0F;
    double time = 0.0; ///< Seconds of the simulation: moves the waves of materials.
    /// How far `time` has moved on since the previous frame: water in motion keeps a shorter
    /// history of its reflections (docs/rendering.md §9.7).
    double timeStep = 0.0;
    /// Seconds since the previous frame: the auto-exposure adaptation step.
    float deltaSeconds = 0.0F;
    /// Sounds to trace for Renderer::acoustics() (docs/audio.md §7), at most
    /// gpu::kMaxAcousticSources.
    std::span<const AcousticSourceDesc> acousticSources;
};

/// Readbacks a frame may request (bit flags).
enum class Readback : std::uint8_t {
    None = 0,
    Radiance = 1U << 0U,   ///< Pre-DRT scene radiance, linear Rec.2020 nits, RGBA float.
    Display = 1U << 1U,    ///< Encoded output: RGBA8 (SDR) or A2B10G10R10 words (HDR10).
    Motion = 1U << 2U,     ///< Motion vectors, pixels, RG float.
    Visibility = 1U << 3U, ///< VisBuffer (instance, meshlet << 7 | triangle), RG uint.
    Pick = 1U << 4U,
    Depth = 1U << 5U, ///< D32 infinite Reverse-Z: near = 1, background = 0.
    /// DenoiserReadback (docs/rfc/0005-neural-denoising.md §4.2): Temporal frames whose internal
    /// extent equals the output extent only. One buffer serves every frame slot, so read each
    /// frame's planes back before the next frame that requests them.
    Denoiser = 1U << 6U,
    /// Mean and Converge frames at the output extent: the accumulated radiance before aerial
    /// perspective, fog and post-processing; linear Rec.2020 nits, RGBA float.
    Accumulated = 1U << 7U,
};

[[nodiscard]] constexpr Readback operator|(Readback a, Readback b) noexcept {
    // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): flag combinations.
    return static_cast<Readback>(static_cast<std::uint8_t>(a) | static_cast<std::uint8_t>(b));
}
[[nodiscard]] constexpr bool has(Readback set, Readback bit) noexcept {
    return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(bit)) != 0;
}

/// The display rendering transform's look (docs/rendering.md §10.3).
enum class DrtLook : std::uint8_t {
    Aces, ///< ACES 2.0 Output Transform.
    Agx,  ///< AgX; AgX-HDR (shoulder converging to the peak) on HDR10 and scRGB.
};

/// DRT preset: display peak and limiting gamut, separate from the encoding (rendering.md §10.3).
/// SDR encodings take only 100 cd/m² with Rec.709 limiting primaries.
struct DisplayTransform {
    float peakNits = 100.0F;
    color::RgbColorSpace limiting = color::kRec709;
    DrtLook look = DrtLook::Aces;
};

/// The presets of rendering.md §10.3.
enum class DrtPreset : std::uint8_t {
    Sdr,            ///< 100 cd/m², Rec.709.
    Hdr500,         ///< P3-D65.
    Hdr1000,        ///< P3-D65.
    Hdr2000,        ///< P3-D65.
    Hdr4000,        ///< P3-D65.
    Hdr1000Rec2020, ///< The HDR10 and scRGB default.
    Matched, ///< The queried peak clamped to [400, 4000]; the display's primaries, else P3-D65.
};

/// `displayPeakNits` and `displayPrimaries` describe the display (Matched only).
[[nodiscard]] DisplayTransform
drtPreset(DrtPreset preset, DrtLook look, double displayPeakNits,
          const std::optional<color::RgbColorSpace>& displayPrimaries);

/// What an HDR10 display is told about the output of `transform`.
[[nodiscard]] rhi::HdrMetadata hdrMetadata(const DisplayTransform& transform);

/// Charter §13 stage 7 (docs/ui.md §2.1): records the UI into the frame graph. The renderer and
/// render_2d are siblings, so the application connects them.
struct OverlayRecorder {
    /// `target` is UIColorAndAlpha, an RGBA16F color attachment of `extent` pixels with undefined
    /// contents: the first pass clears it. Write premultiplied linear Rec.709, 1.0 = paper white.
    /// Returns the target after its last write, or `target` itself when nothing was drawn.
    Result<rg::TextureId> (*record)(void* context, rg::RenderGraph& graph, rg::TextureId target,
                                    platform::Extent extent) = nullptr;
    void* context = nullptr;
    /// Same output as record(), restricted to a rectangle in the full extent.
    Result<rg::TextureId> (*recordArea)(void* context, rg::RenderGraph& graph, rg::TextureId target,
                                        platform::Extent extent, rhi::RenderingArea area) = nullptr;
};

/// What a frame does about the scene.
enum class SceneMode : std::uint8_t {
    Render,
    /// And keeps the image for later ShowHeld frames.
    RenderAndHold,
    /// The image that the last RenderAndHold frame left, under a new overlay (docs/ui.md §2.5).
    /// FrameDesc is ignored, no 3D pass runs, only Readback::Display is available, and the next 3D
    /// frame goes on from the histories that are there.
    ShowHeld,
    /// A menu-only frame, the overlay on black (docs/ui.md §2.3). As ShowHeld, but the next 3D
    /// frame resets its history.
    None,
};

/// Pixels of a frame target.
struct TargetRect {
    std::uint32_t x = 0;
    std::uint32_t y = 0;
    platform::Extent extent;
    bool operator==(const TargetRect&) const = default;
};

/// Where a frame goes. Without a swapchain, an offscreen target of `extent` is used.
struct FrameTarget {
    rhi::SwapchainHandle swapchain;
    rhi::TextureHandle swapchainImage; ///< From acquireNextImage().
    platform::Extent extent;
    /// The part of the target that the scene fills, at its size and with its aspect ratio; around
    /// it the overlay is on black. Null: all of it, which a swapchain with generated frames needs.
    std::optional<TargetRect> viewport;
    rhi::DisplayEncoding encoding = rhi::DisplayEncoding::Sdr;
    Readback readbacks = Readback::None;
    std::array<std::uint32_t, 2> pickPixel{0, 0}; ///< In the viewport.
    bool testPattern = false; ///< Encode gray bands of 100/203/400/1000 nits instead (A10).
    /// Null: ACES at the encoding's default, Sdr for SDR and Hdr1000Rec2020 otherwise.
    std::optional<DisplayTransform> displayTransform;
    /// Composited over the scene in linear light before the encoding; null: no UI.
    std::optional<OverlayRecorder> overlay;
    /// Luminance of UI white on HDR10 and scRGB, cd/m². SDR UI white is code value 255.
    float paperWhiteNits = 203.0F;
    SceneMode scene = SceneMode::Render;
    /// Viewport pixel to probe for linear Rec.2020 radiance and luminance (cd/m²); null: no probe.
    std::optional<std::array<std::uint32_t, 2>> probePixel;
    /// Fraction of the viewport width in [0, 1]. Right of it is the image of the last
    /// Accumulation::Converge frame with SceneMode::RenderAndHold, left of it the live one; null:
    /// no split.
    std::optional<float> referenceSplit;
    /// Changes since the previous submitted held overlay. Empty means nothing has changed.
    /// nullopt refreshes the whole image. Used by ShowHeld with an area recorder.
    std::optional<rhi::RenderingArea> overlayDamage;
};

struct PickHit {
    bool hit = false;
    std::uint32_t entity = 0;
    std::uint32_t material = 0;
    Vec3d position; ///< Absolute world position (camera origin added in double).
};

/// The denoiser's inputs as dn_temporal saw them, copied right after it (docs/rendering.md §6).
/// Each plane holds one texel per pixel in row order; halves are IEEE f16 bit patterns, RGBA.
/// Readback::Denoiser fills it; other frames leave it empty.
struct DenoiserReadback {
    std::vector<std::uint16_t> diffuse;        ///< Demodulated, pre-exposed; w hit distance (m).
    std::vector<std::uint16_t> specular;       ///< Demodulated, pre-exposed; w hit distance (m).
    std::vector<std::uint16_t> diffuseAlbedo;  ///< Diffuse demodulation factor.
    std::vector<std::uint16_t> specularAlbedo; ///< Specular demodulation factor.
    std::vector<std::uint16_t> emission;       ///< Pre-exposed, added after remodulation.
    std::vector<std::uint16_t> normal;         ///< Shading normal; w roughness.
    /// dn_temporal's output, the first À-Trous input: rgb, w filter standard deviation.
    std::vector<std::uint16_t> temporalDiffuse;
    std::vector<std::uint16_t> temporalSpecular;
    /// dn_temporal's fast history: diffuse luminance and hit distance, then specular; the hit
    /// distances set the À-Trous radii.
    std::vector<std::uint16_t> fast;
    std::vector<float> position;           ///< Camera-relative xyz; w distance (0 = empty).
    std::vector<float> motion;             ///< Surface motion in pixels, RG.
    std::vector<std::uint32_t> visibility; ///< VisBuffer RG: instance, meshlet << 7 | triangle.
    /// The last À-Trous iteration's output, dn_compose's input: rgb, w standard deviation.
    std::vector<std::uint16_t> filteredDiffuse;
    std::vector<std::uint16_t> filteredSpecular;
    /// The direct signal (pre-exposed, over the sum of both demodulation factors) as lit, after
    /// dn_temporal and after the last À-Trous iteration.
    std::vector<std::uint16_t> direct;
    std::vector<std::uint16_t> temporalDirect;
    std::vector<std::uint16_t> filteredDirect;
};

struct FrameReadback {
    std::uint32_t width = 0; ///< Of the viewport, as all planes but `display`.
    std::uint32_t height = 0;
    platform::Extent displayExtent; ///< FrameTarget::extent.
    rhi::DisplayEncoding encoding = rhi::DisplayEncoding::Sdr;
    std::vector<float> radiance;           ///< RGBA per pixel.
    std::vector<std::uint32_t> display;    ///< One packed word per pixel; RGBA16F (two) for scRGB.
    std::vector<float> motion;             ///< RG per pixel.
    std::vector<std::uint32_t> visibility; ///< RG per pixel.
    std::vector<float> depth;              ///< Reverse-Z per pixel, not linear meters.
    std::vector<float> accumulated;        ///< RGBA per pixel.
    std::optional<PickHit> pick;
    std::optional<float> probeNits;    ///< CIE Y luminance (cd/m²) at FrameTarget::probePixel.
    std::optional<Vec3> probeRadiance; ///< Linear Rec.2020 radiance (cd/m²) at probePixel.
    DenoiserReadback denoiser;
};

inline constexpr std::uint8_t kNotInTlas = 0xFF;
/// Streaming reads between stagingFor() and commitResidency() (docs/geometry.md §6.1).
inline constexpr std::uint32_t kMaxStreamingReads = 32;

struct GpuStats {
    std::vector<rg::PassTiming> passes; ///< Device ticks; see rhi::Device::timestampPeriod().
    rhi::MemoryStats memory;
    std::uint32_t triangles = 0; ///< Triangles of all submitted instances.
    /// VisBuffer meshlets drawn (both occlusion phases), published kFramesInFlight frames late.
    std::uint32_t drawnMeshlets = 0;
    /// TLAS residency of the last frame (docs/geometry.md §5.1), per FrameDesc::instances entry:
    /// the BLAS LOD its rays hit, or kNotInTlas.
    std::vector<std::uint8_t> blasLods;
    /// Streamed resources of one category (docs/geometry.md §6), as of the last frame. A part is
    /// a mip level, a fine page or a BLAS LOD (which is built, not uploaded).
    struct Residency {
        std::uint64_t residentBytes = 0; ///< Allocated now.
        std::uint64_t wantedBytes = 0;   ///< With every wanted part.
        std::uint32_t missing = 0;       ///< Wanted parts not resident (budget or I/O).
        std::uint32_t evicted = 0;       ///< Parts dropped by this frame.
        std::uint64_t uploadedBytes = 0; ///< Parts made resident by this frame.
        /// Promotions deferred because an allocation failed despite the budget check (§6.1).
        std::uint32_t failedAllocations = 0;
    };
    Residency textures;               ///< Streamed images (§6.3).
    Residency geometry;               ///< Meshes with a fine page (§6.2).
    Residency accelerationStructures; ///< BLAS LODs besides each mesh's always resident one (§5.2).
    /// GPU skinning of the last frame (docs/animation.md §4).
    struct Skinning {
        std::uint32_t dispatches = 0; ///< One per skinned instance.
        std::uint32_t refits = 0;     ///< BLAS updated in place; the others were built.
        std::uint32_t builds = 0;
    };
    Skinning skinning;
    platform::Extent internalExtent; ///< Internal extent of the last rendered frame.
    float ev100 = 0.0F; ///< EV100 of the last rendered frame (adapted under ExposureMode::Auto).
    /// Dynamic resolution (docs/rendering.md §7.3): the device frames (rhi::Device::frameIndex())
    /// whose timings are in the controller's open window, oldest first.
    std::vector<std::uint64_t> scaleSampleFrames;
    bool usedSolidView = false;               ///< Last frame rendered with the editor solid view.
    bool builtAccelerationStructures = false; ///< Last frame built or refit a BLAS or TLAS.
    bool tracedRays = false;                  ///< Last frame dispatched any ray-tracing pass.
};

struct PipelineProgress {
    std::uint32_t ready = 0;
    std::uint32_t total = 0;

    [[nodiscard]] bool done() const noexcept { return ready == total; }
};

class Renderer {
public:
    /// Queues the pipeline builds on `device`'s job system (rhi::DeviceDesc::jobs; inline without
    /// one) and returns. Poll pipelineProgress() to present without a stall: a renderFrame() before
    /// it is done() joins every outstanding build. That startup join is the one exception to
    /// "a missing pipeline never delays the frame" (Charter §7.5, #96 A11), as every frame may
    /// use any pass (the lighting, the optional passes a FrameDesc turns on).
    [[nodiscard]] static Result<std::unique_ptr<Renderer>> create(rhi::Device& device,
                                                                  const RendererDesc& desc);
    ~Renderer();
    Renderer(const Renderer&) = delete;
    Renderer& operator=(const Renderer&) = delete;
    Renderer(Renderer&&) = delete;
    Renderer& operator=(Renderer&&) = delete;

    /// Builds meshlets and GPU buffers; the BLAS is built on the next frame.
    [[nodiscard]] Result<MeshId> addMesh(const MeshData& mesh);
    /// Enable emission on an opted-out mesh using its original, unchanged object-space geometry.
    /// The caller owns that geometry (e.g. a cooked asset) and must supply the same mesh data.
    [[nodiscard]] Result<void> enableMeshEmission(MeshId id,
                                                  std::span<const gpu::MeshVertex> vertices,
                                                  std::span<const std::uint32_t> indices);
    [[nodiscard]] Result<ImageId> addImage(const ImageData& image);
    /// Decodes a compressed TSNC neural texture set on the GPU into 1..4 standard images with
    /// full mip chains, becoming resident on the next renderFrame() just like addImage().
    [[nodiscard]] Result<std::vector<ImageId>> addNeuralTextureSet(const NeuralTextureSetDesc& set);
    [[nodiscard]] Result<MaterialId> addMaterial(const MaterialDesc& material);
    /// Releases the mesh's GPU memory once the frames in flight are done with it. Instances
    /// that still name it fail the next frame. NotFound for unknown ids.
    [[nodiscard]] Result<void> removeMesh(MeshId id);
    /// Like removeMesh; InvalidArgument while a material still samples the image. Lights that
    /// still name it fail the next frame.
    [[nodiscard]] Result<void> removeImage(ImageId id);
    [[nodiscard]] Result<void> updateMaterial(MaterialId id, const MaterialDesc& material);
    /// Instances and decals that still name it fail the next frame. NotFound for unknown ids.
    [[nodiscard]] Result<void> removeMaterial(MaterialId id);
    /// Whether an instance with this material can hold a MirrorDesc.
    [[nodiscard]] bool isMirror(MaterialId id) const;
    /// Between frames: the next one makes fog volumes of this size and starts their history anew.
    void setFogGrid(FogGrid grid);
    /// Fine pages, then image levels, wanted but not yet loaded, each highest priority first;
    /// renderFrame refreshes the list. Requests taken by stagingFor() leave it until they are
    /// committed.
    [[nodiscard]] std::span<const ResidencyRequest> residencyRequests() const;
    /// Host memory for the request's bytes, valid until commitResidency(). OutOfMemory when
    /// kMaxStreamingReads are in flight, this frame's staging cap is used or Staging is full;
    /// InvalidArgument for a request residencyRequests() does not list.
    [[nodiscard]] Result<std::span<std::byte>> stagingFor(const ResidencyRequest& request);
    /// Hands the filled bytes to the next renderFrame(), or, when the read failed, drops them;
    /// a dropped level is requested again.
    void commitResidency(const ResidencyRequest& request, bool filled);
    /// Triangle count of a mesh (0 for unknown ids).
    [[nodiscard]] std::uint32_t triangleCount(MeshId mesh) const;

    /// How far the pipeline builds are, without waiting; the error of a failed build.
    [[nodiscard]] Result<PipelineProgress> pipelineProgress();
    /// Declares and executes one frame. Requires a frame opened by rhi::Device::beginFrame().
    [[nodiscard]] Result<void> renderFrame(const FrameDesc& frame, const FrameTarget& target);
    /// Waits for the most recent frame that requested readbacks and returns them.
    [[nodiscard]] Result<FrameReadback> readback();
    /// Pass timings (published kFramesInFlight frames late) and memory of the last frame.
    [[nodiscard]] GpuStats stats() const;
    struct FrameSpan {
        std::uint64_t frame;
        std::uint64_t ticks;
    };
    [[nodiscard]] std::optional<FrameSpan> frameSpan() const noexcept;
    /// Publish timings after an empty device beginFrame(), for sequence tail frames.
    void collectFrameTimings();
    /// What FrameDesc::acousticSources sound like, once rhi::Device::beginFrame() opened a frame:
    /// that of kFramesInFlight frames ago. Empty after FrameDesc::resetHistory until the next one.
    [[nodiscard]] const Acoustics& acoustics();
    /// Whether this build, GPU and driver run `upscaler`; Taau and Fsr3 always run.
    [[nodiscard]] bool upscalerAvailable(Upscaler upscaler) const;

    struct Impl;

private:
    friend struct RendererTestAccess;
    explicit Renderer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace kagami::renderer
