// SPDX-License-Identifier: Apache-2.0
#include "doc_schema.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <utility>

namespace kagami::editor {
namespace {

using Kind = DocType::Kind;
using Names = DocType::Names;

constexpr double kMost = std::numeric_limits<double>::max();

// The kinds of values.

constexpr DocType number(double least, double most, std::string_view unit = {}) {
    return {.kind = Kind::Number, .least = least, .most = most, .unit = unit};
}
constexpr DocType whole(double least, double most, std::string_view unit = {}) {
    return {.kind = Kind::Number, .least = least, .most = most, .whole = true, .unit = unit};
}
constexpr DocType vector(std::uint8_t count, double least = -kMost, std::string_view unit = {}) {
    return {.kind = Kind::Vector, .least = least, .unit = unit, .count = count};
}
constexpr DocType choice(std::span<const std::string_view> options) {
    return {.kind = Kind::Choice, .options = options};
}
constexpr DocType name(Names names) {
    return {.kind = Kind::Name, .names = names};
}
constexpr DocType asset(std::string_view kind) {
    return {.kind = Kind::Asset, .assets = kind};
}
constexpr DocType object(std::span<const DocField> fields) {
    return {.kind = Kind::Object, .fields = fields};
}
constexpr DocType list(const DocType& element, std::string_view fresh) {
    return {.kind = Kind::List, .element = &element, .fresh = fresh};
}
constexpr DocType map(const DocType& element, std::string_view fresh) {
    return {.kind = Kind::Map, .element = &element, .fresh = fresh};
}

constexpr DocType kText{};
constexpr DocType kToggle{.kind = Kind::Toggle};
constexpr DocType kNumber = number(-kMost, kMost);
constexpr DocType kUnit = number(0, 1);
constexpr DocType kPositive = number(0, kMost);
constexpr DocType kMeters = number(0, kMost, "m");
constexpr DocType kSeconds = number(0, 3600, "s");
constexpr DocType kFade = number(0, 60, "s");
constexpr DocType kIndex = number(1, 10);
constexpr DocType kRadians = number(-kMost, kMost, "rad");
constexpr DocType kFov = number(0.02, 3.1, "rad");
constexpr DocType kNanometers = number(0, kMost, "nm");
constexpr DocType kColor{.kind = Kind::Color, .least = 0, .most = 1, .count = 3};
constexpr DocType kColorOpacity{.kind = Kind::Color, .least = 0, .most = 1, .count = 4};
constexpr DocType kRadiance = vector(3, 0, "nit");
constexpr DocType kHexColor{.kind = Kind::HexColor};
constexpr DocType kDirection = vector(3);
constexpr DocType kPosition = vector(3, -kMost, "m");
constexpr DocType kExtents = vector(3, 0, "m");
constexpr DocType kRotation{.kind = Kind::Rotation};
constexpr DocType kTexture = asset("texture");
constexpr DocType kSound = asset("sound");
constexpr DocType kAnySound = asset("sound sound_cue");
constexpr DocType kPhysicsMaterial = asset("physics_material");

constexpr std::array<std::string_view, 13> kAcousticNames{
    "auto",  "concrete", "brick",  "stone",  "plaster", "wood",  "glass",
    "metal", "ceramic",  "carpet", "fabric", "foliage", "gravel"};
constexpr std::array<std::string_view, 5> kBusNames{"Music", "Ambience", "Effects", "Voice", "Ui"};

constexpr DocField field(std::string_view key, std::string_view chinese, const DocType& type,
                         std::string_view initial = {}, std::string_view when = {}) {
    return {.key = key, .chinese = chinese, .type = &type, .initial = initial, .when = when};
}

constexpr DocType kAcoustic = choice(kAcousticNames);
constexpr DocType kBus = choice(kBusNames);

// Materials (docs/rendering.md, RFC 0003).

constexpr std::array<std::string_view, 3> kAlphaNames{"opaque", "mask", "blend"};
constexpr DocType kAlpha = choice(kAlphaNames);
constexpr std::array<std::string_view, 3> kToonNames{"generic", "face", "hair"};
constexpr DocType kToonModel = choice(kToonNames);
constexpr DocType kShift = number(-1, 1);
constexpr DocType kExponent = number(1, kMost);
constexpr DocType kLinePixels = number(0, 4, "px");
constexpr DocType kRimPixels = number(0, 16, "px");
constexpr DocType kWaveLength = number(0.01, 100, "m");

constexpr std::array kToonFields{
    field("model", "着色模型", kToonModel, "\"generic\""),
    field("shadeColor", "暗面颜色", kColor, "[0, 0, 0]"),
    field("shadeMultiplyTexture", "暗面贴图", kTexture, "\"\""),
    field("shadingShift", "明暗分界偏移", kShift, "0"),
    field("shadingShiftTexture", "分界偏移贴图", kTexture, "\"\""),
    field("shadingShiftTextureScale", "分界偏移贴图强度", kNumber, "1"),
    field("shadingToony", "分界硬度", kUnit, "0.9"),
    field("giEqualization", "环境光均匀化", kUnit, "0.9"),
    field("shadowStrength", "投影强度", kUnit, "1"),
    field("shadowMaskTexture", "手绘阴影贴图", kTexture, "\"\""),
    field("rimColor", "边缘光颜色", kColor, "[0, 0, 0]"),
    field("rimMultiplyTexture", "边缘光贴图", kTexture, "\"\""),
    field("rimLightingMix", "边缘光受光比例", kUnit, "1"),
    field("rimFresnelPower", "边缘光指数", kPositive, "5"),
    field("rimLift", "边缘光偏移", kNumber, "0"),
    field("depthRimWidth", "深度边缘光宽度", kRimPixels, "0"),
    field("depthRimColor", "深度边缘光颜色", kColor, "[1, 1, 1]"),
    field("outlineWidth", "描边宽度", kLinePixels, "0"),
    field("outlineColor", "描边颜色", kColor, "[0, 0, 0]"),
    field("specularStrength", "高光强度", kPositive, "1"),
    field("specularToony", "高光硬度", kUnit, "0"),
    field("faceTexture", "脸部阴影贴图", kTexture, "\"\"", "model=face"),
    field("throughHair", "透过头发", kUnit, "0"),
    field("highlightShiftTexture", "高光偏移贴图", kTexture, "\"\"", "model=hair"),
    field("highlightShiftTextureScale", "高光偏移贴图强度", kNumber, "1", "model=hair"),
    field("primaryColor", "第一高光颜色", kColor, "[0.2, 0.2, 0.2]", "model=hair"),
    field("primaryShift", "第一高光偏移", kNumber, "0", "model=hair"),
    field("primaryExponent", "第一高光锐度", kExponent, "200", "model=hair"),
    field("secondaryColor", "第二高光颜色", kColor, "[0.1, 0.1, 0.1]", "model=hair"),
    field("secondaryShift", "第二高光偏移", kNumber, "-0.1", "model=hair"),
    field("secondaryExponent", "第二高光锐度", kExponent, "40", "model=hair"),
};
constexpr DocType kToon = object(kToonFields);

constexpr std::array kMaterialFields{
    field("baseColor", "底色", kColorOpacity, "[1, 1, 1, 1]"),
    field("baseColorTexture", "底色贴图", kTexture, "\"\""),
    field("metallic", "金属度", kUnit, "1"),
    field("roughness", "粗糙度", kUnit, "1"),
    field("metalRoughTexture", "金属粗糙贴图", kTexture, "\"\""),
    field("normalTexture", "法线贴图", kTexture, "\"\""),
    field("normalScale", "法线强度", kPositive, "1"),
    field("emissive", "自发光 nit", kRadiance, "[0, 0, 0]"),
    field("emissiveTexture", "自发光贴图", kTexture, "\"\""),
    field("specular", "高光强度", kUnit, "1"),
    field("specularColor", "高光颜色", kColor, "[1, 1, 1]"),
    field("ior", "折射率", kIndex, "1.5"),
    field("alphaMode", "透明方式", kAlpha, "\"opaque\""),
    field("alphaCutoff", "透明裁切", kPositive, "0.5", "alphaMode=mask"),
    field("doubleSided", "双面", kToggle, "false"),
    field("transmission", "透射", kUnit, "0"),
    field("transmissionTexture", "透射贴图", kTexture, "\"\""),
    field("thickness", "厚度", kMeters, "0"),
    field("thicknessTexture", "厚度贴图", kTexture, "\"\""),
    field("attenuationDistance", "吸收距离", kMeters, "0"),
    field("attenuationColor", "吸收颜色", kColor, "[1, 1, 1]"),
    field("dispersion", "色散", kPositive, "0"),
    field("clearcoat", "清漆", kUnit, "0"),
    field("clearcoatTexture", "清漆贴图", kTexture, "\"\""),
    field("clearcoatRoughness", "清漆粗糙度", kUnit, "0"),
    field("clearcoatRoughnessTexture", "清漆粗糙贴图", kTexture, "\"\""),
    field("clearcoatNormalTexture", "清漆法线贴图", kTexture, "\"\""),
    field("clearcoatNormalScale", "清漆法线强度", kPositive, "1"),
    field("sheenColor", "绒光颜色", kColor, "[0, 0, 0]"),
    field("sheenColorTexture", "绒光颜色贴图", kTexture, "\"\""),
    field("sheenRoughness", "绒光粗糙度", kUnit, "0"),
    field("sheenRoughnessTexture", "绒光粗糙贴图", kTexture, "\"\""),
    field("anisotropyStrength", "各向异性", kUnit, "0"),
    field("anisotropyRotation", "各向异性方向", kRadians, "0"),
    field("anisotropyTexture", "各向异性贴图", kTexture, "\"\""),
    field("iridescence", "薄膜干涉", kUnit, "0"),
    field("iridescenceTexture", "薄膜干涉贴图", kTexture, "\"\""),
    field("iridescenceIor", "薄膜折射率", kIndex, "1.3"),
    field("iridescenceThicknessMin", "薄膜最小厚度", kNanometers, "100"),
    field("iridescenceThicknessMax", "薄膜最大厚度", kNanometers, "400"),
    field("iridescenceThicknessTexture", "薄膜厚度贴图", kTexture, "\"\""),
    field("diffuseTransmission", "漫透射", kUnit, "0"),
    field("diffuseTransmissionTexture", "漫透射贴图", kTexture, "\"\""),
    field("diffuseTransmissionColor", "漫透射颜色", kColor, "[1, 1, 1]"),
    field("diffuseTransmissionColorTexture", "漫透射颜色贴图", kTexture, "\"\""),
    field("subsurfaceRadius", "次表面散射半径 m", kExtents, "[0, 0, 0]"),
    field("waveSlope", "水波坡度", kUnit, "0"),
    field("waveLength", "水波长度", kWaveLength, "0.5"),
    field("acoustic", "声学材质", kAcoustic, "\"auto\""),
    field("toon", "卡通", kToon),
};
constexpr DocType kMaterial = object(kMaterialFields);

// Meshes made from a recipe.

constexpr DocType kZeroOne = whole(0, 1);
constexpr std::array kRecipeMaterialFields{
    field("baseColor", "底色", kColorOpacity, "[1, 1, 1, 1]"),
    field("metallic", "金属度", kUnit, "1"),
    field("roughness", "粗糙度", kUnit, "1"),
    field("emissive", "自发光 nit", kRadiance, "[0, 0, 0]"),
    field("specular", "高光强度", kUnit, "1"),
    field("specularColor", "高光颜色", kColor, "[1, 1, 1]"),
    field("ior", "折射率", kIndex, "1.5"),
    field("doubleSided", "双面", kZeroOne, "0"),
    field("transmission", "透射", kUnit, "0"),
    field("thickness", "厚度", kMeters, "0"),
    field("attenuationDistance", "吸收距离", kMeters, "0"),
    field("attenuationColor", "吸收颜色", kColor, "[1, 1, 1]"),
    field("dispersion", "色散", kPositive, "0"),
    field("clearcoat", "清漆", kUnit, "0"),
    field("clearcoatRoughness", "清漆粗糙度", kUnit, "0"),
    field("sheenColor", "绒光颜色", kColor, "[0, 0, 0]"),
    field("sheenRoughness", "绒光粗糙度", kUnit, "0"),
    field("anisotropyStrength", "各向异性", kUnit, "0"),
    field("anisotropyRotation", "各向异性方向", kRadians, "0"),
    field("iridescence", "薄膜干涉", kUnit, "0"),
    field("iridescenceIor", "薄膜折射率", kIndex, "1.3"),
    field("iridescenceThicknessMin", "薄膜最小厚度", kNanometers, "100"),
    field("iridescenceThicknessMax", "薄膜最大厚度", kNanometers, "400"),
    field("diffuseTransmission", "漫透射", kUnit, "0"),
    field("diffuseTransmissionColor", "漫透射颜色", kColor, "[1, 1, 1]"),
    field("subsurfaceRadius", "次表面散射半径 m", kExtents, "[0, 0, 0]"),
    field("waveSlope", "水波坡度", kUnit, "0"),
    field("waveLength", "水波长度", kWaveLength, "0.5"),
    field("acoustic", "声学材质", kAcoustic, "\"auto\""),
};
constexpr DocType kRecipeMaterial = object(kRecipeMaterialFields);

constexpr std::array<std::string_view, 10> kShapeNames{
    "box", "sphere", "plane", "prism", "panel", "room", "rock", "column", "arch", "terrain"};
constexpr DocType kShape = choice(kShapeNames);
constexpr DocType kRings = whole(2, 1024);
constexpr DocType kSegments = whole(3, 1024);
constexpr DocType kDensity = whole(0, 547);
constexpr DocType kSeed = whole(0, 16777215);
constexpr DocType kWindow = vector(2, 0, "m");

constexpr std::array kRecipeFields{
    field("shape", "形状", kShape),
    field("min", "最小角 m", kPosition, "[-0.5, -0.5, -0.5]", "shape=box"),
    field("max", "最大角 m", kPosition, "[0.5, 0.5, 0.5]", "shape=box"),
    field("radius", "半径", kMeters, "0.5", "shape=sphere"),
    field("rings", "环数", kRings, "16", "shape=sphere"),
    field("segments", "分段数", kSegments, "32", "shape=sphere"),
    field("size", "边长", kMeters, "1", "shape=plane"),
    field("side", "底边", kMeters, "1", "shape=prism"),
    field("length", "长度", kMeters, "1", "shape=prism"),
    field("interior", "室内尺寸 m", kExtents, "[6, 3, 8]", "shape=room"),
    field("wallThickness", "墙厚", kMeters, "0.2", "shape=room"),
    field("windowSize", "窗户尺寸 m", kWindow, "[2, 1.4]", "shape=room"),
    field("windowSill", "窗台高度", kMeters, "0.9", "shape=room"),
    field("density", "密度", kDensity, "32", "shape=column arch terrain rock"),
    field("seed", "随机种子", kSeed, "1", "shape=rock column arch terrain"),
    field("material", "材质", kRecipeMaterial, "{}"),
};
constexpr DocType kRecipe = object(kRecipeFields);

constexpr DocType kFriction = number(0, 1000);

constexpr std::array kSurfaceFields{
    field("friction", "摩擦", kFriction, "0.5"),
    field("restitution", "弹性", kUnit, "0"),
    field("surface", "表面名称", kText, "\"\""),
};
constexpr DocType kSurface = object(kSurfaceFields);

// Sound (docs/gameplay.md §8).

constexpr DocType kWeight = number(0.001, 1000);
constexpr DocType kGain = number(0, 16);
constexpr DocType kPitch = number(0.25, 4);
constexpr DocType kGainRange{.kind = Kind::Vector, .least = 0, .most = 16, .count = 2};
constexpr DocType kPitchRange{.kind = Kind::Vector, .least = 0.25, .most = 4, .count = 2};
constexpr DocType kEarDistance = number(0.01, 10000, "m");
constexpr DocType kInstances = whole(0, 64);
constexpr DocType kTempo = number(20, 400, "bpm");
constexpr DocType kBeats = whole(1, 32);

constexpr std::array kVariantFields{
    field("sound", "声音", kSound),
    field("weight", "权重", kWeight, "1"),
};
constexpr DocType kVariant = object(kVariantFields);

constexpr DocType kVariants = list(kVariant, R"({"sound": ""})");
constexpr std::array kCueFields{
    field("variants", "变体", kVariants),
    field("gain", "增益范围", kGainRange, "[1, 1]"),
    field("pitch", "音高范围", kPitchRange, "[1, 1]"),
    field("bus", "混音组", kBus, "\"Effects\""),
    field("minDistance", "参考距离", kEarDistance, "1"),
    field("maxInstances", "同时播放上限", kInstances, "0"),
    field("cooldown", "冷却时间", kSeconds, "0"),
};
constexpr DocType kCue = object(kCueFields);

constexpr std::array kMusicStateFields{
    field("name", "名称", kText),
    field("sound", "声音", kSound),
    field("gain", "增益", kGain, "1"),
};
constexpr DocType kMusicState = object(kMusicStateFields);

constexpr DocType kMusicStates = list(kMusicState, R"({"name": "@", "sound": ""})");
constexpr std::array kMusicFields{
    field("tempo", "速度", kTempo, "120"),
    field("beatsPerBar", "每小节拍数", kBeats, "4"),
    field("fade", "淡入淡出", kFade, "1"),
    field("states", "状态", kMusicStates),
};
constexpr DocType kMusic = object(kMusicFields);

// Sequences (docs/gameplay.md §7).

constexpr std::array<std::string_view, 3> kEaseNames{"linear", "smooth", "step"};
constexpr DocType kEase = choice(kEaseNames);
constexpr DocType kExposure = number(-kMost, kMost, "EV");
constexpr DocType kSpeed = number(-100, 100);
constexpr DocType kDuration = number(0.01, 3600, "s");

constexpr std::array kShotFields{
    field("time", "时间", kSeconds),
    field("camera", "相机实体", kText),
    field("blend", "过渡时间", kFade, "0"),
};
constexpr DocType kShot = object(kShotFields);

constexpr std::array kPlacementFields{
    field("time", "时间", kSeconds),
    field("position", "位置 m", kPosition, "null"),
    field("rotation", "旋转", kRotation, "null"),
    field("ease", "插值", kEase, "\"linear\""),
};
constexpr DocType kPlacement = object(kPlacementFields);

constexpr std::array kLensFields{
    field("time", "时间", kSeconds),
    field("verticalFov", "垂直视角", kFov, "null"),
    field("focusDistance", "对焦距离", kMeters, "null"),
    field("ev100", "曝光 EV100", kExposure, "null"),
    field("ease", "插值", kEase, "\"linear\""),
};
constexpr DocType kLens = object(kLensFields);

constexpr std::array kClipFields{
    field("time", "时间", kSeconds),       field("state", "动画图状态", kText, "\"\""),
    field("fade", "淡入时间", kFade, "0"), field("clip", "动画片段", kText, "\"\""),
    field("speed", "速度", kSpeed, "1"),   field("loop", "循环", kToggle, "true"),
};
constexpr DocType kClip = object(kClipFields);

constexpr std::array kNoiseFields{
    field("time", "时间", kSeconds),
    field("sound", "声音", kAnySound),
    field("gain", "增益", kGain, "1"),
    field("pitch", "音高", kPitch, "1"),
    field("minDistance", "参考距离", kEarDistance, "1"),
    field("bus", "混音组", kBus, "\"Effects\""),
    field("spatial", "有空间位置", kToggle, "true"),
};
constexpr DocType kNoise = object(kNoiseFields);

constexpr std::array kMessageFields{
    field("time", "时间", kSeconds),
    field("name", "消息", kText),
    field("value", "数值", kNumber, "0"),
};
constexpr DocType kMessage = object(kMessageFields);

constexpr DocType kShots = list(kShot, R"({"time": 0, "camera": "camera"})");
constexpr DocType kPlacements = list(kPlacement, R"({"time": 0, "position": [0, 0, 0]})");
constexpr DocType kLenses = list(kLens, R"({"time": 0, "verticalFov": 0.8})");
constexpr DocType kClips = list(kClip, R"({"time": 0, "clip": "clip"})");
constexpr DocType kNoises = list(kNoise, R"({"time": 0, "sound": ""})");
constexpr DocType kMessages = list(kMessage, R"({"time": 0, "name": "message"})");
constexpr std::array kTrackFields{
    field("entity", "实体", kText),  field("transform", "位置与旋转", kPlacements),
    field("lens", "镜头", kLenses),  field("animation", "动画", kClips),
    field("sound", "声音", kNoises), field("message", "消息", kMessages),
};
constexpr DocType kTrack = object(kTrackFields);

constexpr DocType kTracks = list(kTrack, R"({"entity": "@"})");
constexpr std::array kSequenceFields{
    field("duration", "时长", kDuration),
    field("cameras", "镜头切换", kShots),
    field("tracks", "轨道", kTracks),
};
constexpr DocType kSequence = object(kSequenceFields);

// Animation graphs (docs/gameplay.md §4).

constexpr DocType kParameter = name(Names::Parameters);
constexpr DocType kState = name(Names::States);
constexpr DocType kStateOrAny = name(Names::StatesOrAny);
constexpr DocType kParameters = list(kText, R"("@")");

constexpr std::array kBlendClipFields{
    field("at", "参数值", kNumber),
    field("clip", "动画片段", kText),
};
constexpr DocType kBlendClip = object(kBlendClipFields);

constexpr DocType kBlendClips = list(kBlendClip, R"({"at": 0, "clip": "clip"})");
constexpr std::array kBlendFields{
    field("parameter", "参数", kParameter),
    field("clips", "片段", kBlendClips),
};
constexpr DocType kBlend = object(kBlendFields);

constexpr std::array kGraphStateFields{
    field("name", "名称", kText),        field("clip", "动画片段", kText, "\"\""),
    field("speed", "速度", kSpeed, "1"), field("loop", "循环", kToggle, "true"),
    field("blend", "混合", kBlend),
};
constexpr DocType kGraphState = object(kGraphStateFields);

constexpr std::array kConditionFields{
    field("parameter", "参数", kParameter, "\"\""),
    field("above", "大于", kNumber, "null"),
    field("below", "小于", kNumber, "null"),
    field("ended", "播放完毕", kToggle, "false"),
};
constexpr DocType kCondition = object(kConditionFields);

constexpr DocType kConditions = list(kCondition, R"({"ended": true})");
constexpr std::array kTransitionFields{
    field("from", "从", kStateOrAny),
    field("to", "到", kState),
    field("seconds", "过渡时间", kFade, "0"),
    field("when", "条件", kConditions),
};
constexpr DocType kTransition = object(kTransitionFields);

constexpr DocType kGraphStates = list(kGraphState, R"({"name": "@", "clip": "clip"})");
constexpr DocType kTransitions =
    list(kTransition, R"({"from": "*", "to": "", "seconds": 0.2, "when": [{"ended": true}]})");
constexpr std::array kGraphFields{
    field("parameters", "参数", kParameters),
    field("states", "状态", kGraphStates),
    field("transitions", "过渡", kTransitions),
};
constexpr DocType kGraph = object(kGraphFields);

// User interfaces (docs/ui.md §4).

constexpr std::array<std::string_view, 9> kNodeNames{
    "box", "text", "image", "button", "toggle", "slider", "text_field", "list", "scroll"};
constexpr std::array<std::string_view, 2> kDirectionNames{"column", "row"};
constexpr std::array<std::string_view, 4> kAlignNames{"start", "center", "end", "stretch"};
constexpr std::array<std::string_view, 3> kTextAlignNames{"start", "center", "end"};
constexpr std::array<std::string_view, 2> kOverflowNames{"wrap", "ellipsis"};
constexpr std::array<std::string_view, 3> kPurposeNames{"normal", "password", "number"};
constexpr std::array<std::string_view, 3> kPropertyNames{"text", "value", "shown"};
constexpr std::array<std::string_view, 3> kSourceNames{"ecs", "luau", "app"};
constexpr std::array<std::string_view, 4> kEventNames{"activate", "valueChanged", "focusChanged",
                                                      "submit"};
constexpr DocType kNodeKind = choice(kNodeNames);
constexpr DocType kFlow = choice(kDirectionNames);
constexpr DocType kAlign = choice(kAlignNames);
constexpr DocType kTextAlign = choice(kTextAlignNames);
constexpr DocType kOverflow = choice(kOverflowNames);
constexpr DocType kPurpose = choice(kPurposeNames);
constexpr DocType kProperty = choice(kPropertyNames);
constexpr DocType kSource = choice(kSourceNames);
constexpr DocType kEvent = choice(kEventNames);
constexpr DocType kNode = name(Names::Nodes);
constexpr DocType kPixels = number(0, 16384, "px");
constexpr DocType kLeft = number(-kMost, kMost, "px");
constexpr DocType kTextSize = number(1, 1024, "px");
constexpr DocType kEdges = vector(4, 0, "px");
constexpr DocType kLines = whole(1, 1000);

constexpr std::array kAbsoluteFields{
    field("x", "X", kLeft),
    field("y", "Y", kLeft),
    field("width", "宽", kPixels),
    field("height", "高", kPixels),
};
constexpr DocType kAbsolute = object(kAbsoluteFields);

constexpr std::array kStyleFields{
    field("direction", "排列方向", kFlow, "\"column\""),
    field("mainAlign", "主轴对齐", kAlign, "\"start\""),
    field("crossAlign", "交叉轴对齐", kAlign, "\"stretch\""),
    field("padding", "内边距", kPixels, "0"),
    field("gap", "间距", kPixels, "0"),
    field("grow", "伸展", kPositive, "0"),
    field("minWidth", "最小宽度", kPixels, "0"),
    field("minHeight", "最小高度", kPixels, "0"),
    field("maxWidth", "最大宽度", kPositive, "null"),
    field("maxHeight", "最大高度", kPositive, "null"),
    field("absolute", "绝对位置", kAbsolute),
};
constexpr DocType kStyle = object(kStyleFields);

constexpr std::array kPaintFields{
    field("fill", "填充", kHexColor, "null"),          field("border", "边框", kHexColor, "null"),
    field("accent", "强调色", kHexColor, "null"),      field("radius", "圆角", kPixels, "null"),
    field("borderWidth", "边框宽度", kPixels, "null"),
};
constexpr DocType kPaint = object(kPaintFields);

constexpr std::array kNeighborsFields{
    field("left", "左", kNode, "null"),
    field("right", "右", kNode, "null"),
    field("up", "上", kNode, "null"),
    field("down", "下", kNode, "null"),
};
constexpr DocType kNeighbors = object(kNeighborsFields);

extern const DocType kUiNode;
constexpr DocType kUiNodes = {
    .kind = Kind::List, .element = &kUiNode, .fresh = R"({"kind": "box", "id": "@"})"};
constexpr std::array kUiNodeFields{
    field("kind", "种类", kNodeKind),
    field("id", "标识", kText),
    field("textKey", "文字键", kText, "null", "kind=text button text_field"),
    field("text", "文字", kText, "\"\"", "kind=text button text_field"),
    field("textSize", "字号", kTextSize, "null", "kind=text button text_field"),
    field("textColor", "文字颜色", kHexColor, "null", "kind=text button text_field"),
    field("textAlign", "文字对齐", kTextAlign, "\"start\"", "kind=text"),
    field("font", "字体", kText, "null", "kind=text button text_field"),
    field("overflow", "过长文字", kOverflow, "\"wrap\"", "kind=text button"),
    field("maxLines", "最多行数", kLines, "1", "overflow=ellipsis"),
    field("purpose", "输入类型", kPurpose, "\"normal\"", "kind=text_field"),
    field("value", "初始值", kUnit, "0", "kind=toggle slider"),
    field("image", "图片", kTexture, "null", "kind=image box button"),
    field("slice", "九宫格边距 px", kEdges, "[0, 0, 0, 0]", "kind=image box button"),
    field("width", "宽", kPixels, "0"),
    field("height", "高", kPixels, "0"),
    field("rowHeight", "行高", kPixels, "24", "kind=list"),
    field("style", "布局", kStyle, "{}"),
    field("paint", "外观", kPaint, "{}"),
    field("neighbors", "手柄焦点去向", kNeighbors, "{}"),
    field("children", "子节点", kUiNodes),
};
constexpr DocType kUiNode = object(kUiNodeFields);

constexpr DocType kStrings = map(kText, R"("")");
constexpr DocType kLocales = map(kStrings, "{}");
constexpr std::array kBindingFields{
    field("node", "节点", kNode),     field("property", "属性", kProperty),
    field("source", "来源", kSource), field("entity", "实体", kText, "\"\"", "source=ecs luau"),
    field("key", "键", kText),
};
constexpr DocType kBinding = object(kBindingFields);

constexpr std::array kDispatchFields{
    field("node", "节点", kNode),
    field("event", "事件", kEvent),
    field("action", "输入动作", kText, "\"\""),
    field("script", "脚本函数", kText, "\"\""),
    field("app", "程序命令", kText, "\"\""),
};
constexpr DocType kDispatch = object(kDispatchFields);

constexpr DocType kBindings = list(
    kBinding,
    R"({"node": "", "property": "text", "source": "ecs", "entity": "entity", "key": "Name.value"})");
constexpr DocType kDispatches =
    list(kDispatch, R"({"node": "", "event": "activate", "action": "action"})");
constexpr std::array kInterfaceFields{
    field("defaultLocale", "默认语言", kText), field("root", "节点", kUiNode),
    field("locales", "文字", kLocales),        field("bindings", "数据绑定", kBindings),
    field("dispatch", "事件", kDispatches),
};
constexpr DocType kInterface = object(kInterfaceFields);

constexpr DocType kFont = asset("font");
constexpr DocType kFaces = map(kFont, R"("")");
constexpr DocType kFace = name(Names::Faces);
constexpr DocType kFaceChain = list(kFace, R"("")");
constexpr DocType kFaceChains = map(kFaceChain, "[]");
constexpr std::array kFontSetFields{
    field("faces", "字体", kFaces),
    field("fallback", "默认顺序", kFaceChain),
    field("locales", "各语言的顺序", kFaceChains),
};
constexpr DocType kFontSet = object(kFontSetFields);

// The game (docs/shipping.md §3).

constexpr std::array<std::string_view, 3> kActionNames{"button", "axis", "stick"};
constexpr DocType kActionKind = choice(kActionNames);
constexpr DocType kInputs = list(kText, R"("key:space")");
constexpr DocType kBloom = number(0, 10);
constexpr DocType kRoots = list(kText, R"("@")");
constexpr std::array kActionFields{
    field("name", "名称", kText),
    field("kind", "种类", kActionKind, "\"button\""),
    field("bindings", "按键", kInputs),
};
constexpr DocType kAction = object(kActionFields);

constexpr DocType kActions =
    list(kAction, R"({"name": "@", "kind": "button", "bindings": ["key:space"]})");
constexpr std::array kGameFields{
    field("id", "标识", kText),
    field("title", "标题", kText),
    field("version", "版本", kText),
    field("program", "程序名", kText),
    field("executable", "自带程序", kText, "\"\""),
    field("start", "起始场景", kText, "\"\""),
    field("fonts", "字体集", kText, "\"\""),
    field("hud", "HUD", kText, "\"\""),
    field("menu", "菜单", kText, "\"\""),
    field("bloom", "泛光", kBloom, "0.04"),
    field("vignette", "暗角", kUnit, "0.2"),
    field("roots", "根资产", kRoots),
    field("actions", "输入动作", kActions),
};
constexpr DocType kGame = object(kGameFields);

// Settings in the metas (docs/data_model.md §4).

constexpr std::array<std::string_view, 4> kRoleNames{"color", "data", "hdr", "environment"};
constexpr std::array<std::string_view, 3> kFormatNames{"auto", "pcm", "opus"};
constexpr std::array<std::string_view, 3> kColliderNames{"mesh", "hull", "compound"};
constexpr DocType kRole = choice(kRoleNames);
constexpr DocType kFormat = choice(kFormatNames);
constexpr DocType kColliderMode = choice(kColliderNames);
constexpr DocType kSlots = map(kPhysicsMaterial, R"("")");
constexpr std::array kCollisionFields{
    field("mode", "碰撞形状", kColliderMode),
    field("nodes", "碰撞节点前缀", kText, "\"\""),
    field("materials", "物理材质", kSlots),
};
constexpr DocType kCollision = object(kCollisionFields);

constexpr std::array kClipEventFields{
    field("time", "时间", kSeconds),
    field("name", "名称", kText),
};
constexpr DocType kClipEvent = object(kClipEventFields);

constexpr DocType kClipEvents = list(kClipEvent, R"({"time": 0, "name": "event"})");
constexpr std::array kClipOptionsFields{
    field("rootMotion", "根运动关节", kText, "\"\""),
    field("events", "事件", kClipEvents),
};
constexpr DocType kClipOptions = object(kClipOptionsFields);

constexpr DocType kJoints = list(kText, R"("joint")");
constexpr std::array kChainFields{
    field("joints", "关节", kJoints),
    field("pole", "弯曲方向", kDirection),
    field("foot", "脚腕高度", kMeters, "null"),
};
constexpr DocType kChain = object(kChainFields);

constexpr DocType kChains = map(kChain, R"({"joints": ["", "", ""], "pole": [0, 0, 1]})");
constexpr DocType kClipMap = map(kClipOptions, "{}");
constexpr std::array kIkFields{
    field("hips", "骨盆", kText, "\"\""),
    field("chains", "骨链", kChains),
};
constexpr DocType kIk = object(kIkFields);

constexpr std::array kScatterFields{
    field("meanFreePath", "平均自由程 m", kExtents, "null"),
};
constexpr DocType kScatter = object(kScatterFields);

constexpr DocType kScatters = map(kScatter, R"({"meanFreePath": [0.01, 0.005, 0.003]})");
constexpr DocType kToons = map(kToon, "{}");
constexpr DocType kAcoustics = map(kAcoustic, R"("auto")");
constexpr DocType kScene = asset("scene");
constexpr DocType kScenes = list(kScene, R"("")");
constexpr std::array kModelMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
    field("animation", "导入动画", kToggle, "true"),
    field("head", "头部关节", kText, "null"),
    field("collision", "碰撞", kCollision),
    field("clips", "动画片段", kClipMap),
    field("ik", "反向动力学", kIk),
    field("toon", "卡通材质", kToons),
    field("subsurface", "次表面散射", kScatters),
    field("acoustic", "声学材质", kAcoustics),
};
constexpr DocType kModelMeta = object(kModelMetaFields);

constexpr std::array kRecipeMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
    field("collision", "碰撞", kCollision),
};
constexpr DocType kRecipeMeta = object(kRecipeMetaFields);

constexpr std::array kTextureMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
    field("role", "用途", kRole, "\"color\""),
};
constexpr DocType kTextureMeta = object(kTextureMetaFields);

constexpr std::array kSoundOptionsFields{
    field("format", "编码", kFormat, "\"auto\""),
};
constexpr DocType kSoundOptions = object(kSoundOptionsFields);

constexpr std::array kSoundMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
    field("sound", "声音", kSoundOptions, "{}"),
};
constexpr DocType kSoundMeta = object(kSoundMetaFields);

constexpr std::array kSceneMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
    field("preload", "预加载", kScenes),
};
constexpr DocType kSceneMeta = object(kSceneMetaFields);

constexpr std::array kPlainMetaFields{
    field("guid", "GUID", kText),
    field("source", "源文件", kText, "\"\""),
};
constexpr DocType kPlainMeta = object(kPlainMetaFields);

} // namespace

const DocType* documentType(std::string_view kind) {
    constexpr std::array<std::pair<std::string_view, const DocType*>, 10> kTypes{{
        {"material", &kMaterial},
        {"procmesh", &kRecipe},
        {"physics_material", &kSurface},
        {"sound_cue", &kCue},
        {"music", &kMusic},
        {"sequence", &kSequence},
        {"animgraph", &kGraph},
        {"ui", &kInterface},
        {"fontset", &kFontSet},
        {"game", &kGame},
    }};
    const std::span types(kTypes);
    const auto found =
        std::ranges::find(types, kind, &std::pair<std::string_view, const DocType*>::first);
    return found == types.end() ? nullptr : found->second;
}

const DocType& metaType(std::string_view kind) {
    if (kind == "model") {
        return kModelMeta;
    }
    if (kind == "procmesh") {
        return kRecipeMeta;
    }
    if (kind == "texture") {
        return kTextureMeta;
    }
    if (kind == "sound") {
        return kSoundMeta;
    }
    return kind == "scene" ? kSceneMeta : kPlainMeta;
}

} // namespace kagami::editor
