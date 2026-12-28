// SPDX-License-Identifier: Apache-2.0
#include "labels.hpp"

#include "icons.hpp"

#include <kagami/runtime/world.hpp>

#include <cctype>
#include <format>
#include <map>

namespace kagami::editor {
namespace {

namespace icons = widgets::icons;

/// Every name of the schema that the inspector shows; a test looks for those that are missing.
[[nodiscard]] const std::map<std::string_view, std::string_view>& chinese() {
    static const std::map<std::string_view, std::string_view> kNames{
        {"Ambience", "环境声"},
        {"AnimationGraph", "动画图"},
        {"Animator", "动画播放"},
        {"Atmosphere", "大气"},
        {"AudioMix", "混音"},
        {"AudioSource", "声源"},
        {"Box", "盒"},
        {"Camera", "相机"},
        {"CameraRig", "相机跟随"},
        {"Capsule", "胶囊"},
        {"Character", "角色"},
        {"CharacterInput", "角色输入"},
        {"Collider", "碰撞体"},
        {"Decal", "贴花"},
        {"Diorama", "沙盘"},
        {"Directional", "平行光"},
        {"Discrete", "逐步"},
        {"Distance", "距离"},
        {"Dynamic", "动态"},
        {"Effects", "音效"},
        {"Ellipsoid", "椭球"},
        {"Environment", "环境"},
        {"Fixed", "固定"},
        {"Flurry", "飘落物"},
        {"Fog", "雾"},
        {"FogVolume", "雾区"},
        {"Follow", "跟随"},
        {"FootIk", "脚部 IK"},
        {"Hidden", "隐藏"},
        {"Hinge", "铰链"},
        {"IkTarget", "IK 目标"},
        {"Joint", "关节"},
        {"Kinematic", "运动学"},
        {"Light", "光源"},
        {"Linear", "连续"},
        {"Loop", "循环"},
        {"Map", "贴图"},
        {"Mirror", "镜子"},
        {"Model", "模型"},
        {"Music", "音乐"},
        {"Name", "名称"},
        {"NavAgent", "导航角色"},
        {"NavBlocker", "导航障碍"},
        {"Navigation", "导航"},
        {"Off", "关"},
        {"Once", "一次"},
        {"Orbit", "环绕"},
        {"ParticleEmitter", "粒子发射器"},
        {"Persistent", "存档标识"},
        {"Physical", "物理"},
        {"Position", "按位置"},
        {"Rect", "矩形灯"},
        {"RigidBody", "刚体"},
        {"Script", "脚本"},
        {"ScriptState", "脚本状态"},
        {"Sensor", "感应"},
        {"Sequence", "序列"},
        {"Slider", "滑动"},
        {"Solid", "实体"},
        {"Sphere", "球"},
        {"Spin", "匀速旋转"},
        {"Spot", "聚光灯"},
        {"Static", "静止"},
        {"Sun", "太阳"},
        {"ToonKey", "卡通主光"},
        {"Transform", "变换"},
        {"Ui", "界面"},
        {"Uniform", "单色"},
        {"Velocity", "按速度"},
        {"VirtualCamera", "虚拟相机"},
        {"Visible", "可见"},
        {"Voice", "语音"},
        {"a", "实体 A"},
        {"acceleration", "加速度"},
        {"active", "启用"},
        {"agentHeight", "角色高度"},
        {"agentRadius", "角色半径"},
        {"albedo", "反照率"},
        {"ambience", "环境声"},
        {"anchorA", "锚点 A"},
        {"anchorB", "锚点 B"},
        {"angleFade", "角度淡出"},
        {"angularDamping", "角阻尼"},
        {"angularRadius", "角半径"},
        {"asset", "资产"},
        {"axis", "轴"},
        {"axisA", "轴 A"},
        {"axisB", "轴 B"},
        {"b", "实体 B"},
        {"bladeCount", "光圈叶片"},
        {"blendSeconds", "过渡时间"},
        {"boundsMax", "范围上角"},
        {"boundsMin", "范围下角"},
        {"bus", "总线"},
        {"camera", "相机可见"},
        {"cellSize", "网格大小"},
        {"center", "中心"},
        {"chain", "骨链"},
        {"clip", "动画片段"},
        {"collideConnected", "相互碰撞"},
        {"collider", "碰撞体"},
        {"collidesWith", "碰撞对象组"},
        {"collisionHalfLife", "避障半衰期"},
        {"color", "颜色"},
        {"colorEnd", "结束颜色"},
        {"colorStart", "初始颜色"},
        {"coneAngle", "锥角"},
        {"count", "数量"},
        {"damping", "阻尼比"},
        {"density", "密度"},
        {"distance", "距离"},
        {"duck", "语音压低"},
        {"effects", "音效"},
        {"emission", "自发光"},
        {"ev100", "曝光 EV100"},
        {"fNumber", "光圈值"},
        {"facing", "朝向"},
        {"focalLength", "焦距"},
        {"focusDistance", "对焦距离"},
        {"frequency", "弹簧频率"},
        {"friction", "摩擦"},
        {"g", "各向异性"},
        {"gain", "增益"},
        {"goal", "目标点"},
        {"gobo", "投影图案"},
        {"graph", "动画图"},
        {"gravityFactor", "重力倍数"},
        {"groups", "碰撞组"},
        {"halfExtents", "半尺寸"},
        {"halfHeight", "半高"},
        {"halfU", "半边 U"},
        {"halfV", "半边 V"},
        {"heightFalloff", "高度衰减"},
        {"ies", "IES 配光"},
        {"innerCone", "内锥角"},
        {"intensity", "强度"},
        {"jumpSpeed", "起跳速度"},
        {"key", "编号"},
        {"kind", "类型"},
        {"lifetime", "寿命"},
        {"limitMax", "上限"},
        {"limitMin", "下限"},
        {"linearDamping", "线性阻尼"},
        {"lockedAxes", "锁定轴"},
        {"lookOffset", "注视偏移"},
        {"map", "环境贴图"},
        {"material", "物理材质"},
        {"maxClimb", "最大台阶"},
        {"maxSlope", "最大坡度"},
        {"metallic", "金属度"},
        {"minDistance", "衰减起点"},
        {"mode", "模式"},
        {"model", "模型实体"},
        {"motion", "运动方式"},
        {"motor", "马达"},
        {"motorLimit", "马达上限"},
        {"motorTarget", "马达目标"},
        {"music", "音乐"},
        {"name", "脚本"},
        {"normalA", "法线 A"},
        {"normalB", "法线 B"},
        {"normalTexture", "法线纹理"},
        {"offset", "偏移"},
        {"offsetRotation", "偏移旋转"},
        {"opacity", "不透明度"},
        {"opacityEnd", "结束不透明"},
        {"opacityStart", "初始不透明"},
        {"orthographicHeight", "正交高度"},
        {"outerCone", "外锥角"},
        {"parameters", "参数"},
        {"pitch", "音高"},
        {"playback", "播放方式"},
        {"playing", "播放"},
        {"position", "位置"},
        {"positionHalfLife", "位置半衰期"},
        {"priority", "优先级"},
        {"radiance", "亮度"},
        {"radiansPerSecond", "转速"},
        {"radius", "半径"},
        {"rate", "发射率"},
        {"reach", "探测范围"},
        {"reportContacts", "报告接触"},
        {"response", "着色响应"},
        {"restitution", "弹性"},
        {"role", "作用"},
        {"rootMotion", "根运动"},
        {"rotation", "旋转"},
        {"rotationHalfLife", "旋转半衰期"},
        {"roughness", "粗糙度"},
        {"scale", "缩放"},
        {"scaleMax", "最大缩放"},
        {"scaleMin", "最小缩放"},
        {"seed", "随机种子"},
        {"shape", "形状"},
        {"shapeScale", "形状缩放"},
        {"shutterAngle", "快门角"},
        {"size", "尺寸"},
        {"sizeEnd", "结束大小"},
        {"sizeStart", "初始大小"},
        {"sound", "声音"},
        {"spatial", "空间音效"},
        {"speed", "速度"},
        {"spin", "翻滚"},
        {"state", "状态"},
        {"stopDistance", "停止距离"},
        {"strength", "贴图强度"},
        {"sway", "摆幅"},
        {"swayPeriod", "摆动周期"},
        {"sweep", "扫掠"},
        {"target", "目标"},
        {"texture", "纹理"},
        {"tiltShift", "移轴"},
        {"time", "时间"},
        {"ui", "界面"},
        {"value", "名称"},
        {"values", "数值"},
        {"velocity", "速度"},
        {"verticalFov", "垂直视角"},
        {"voice", "语音"},
        {"weight", "权重"},
        {"yaw", "偏航"},
    };
    return kNames;
}

/// Where the words of the schema name are not enough.
[[nodiscard]] const std::map<std::string_view, std::string_view>& english() {
    static const std::map<std::string_view, std::string_view> kNames{
        {"a", "Entity A"},       {"b", "Entity B"},      {"ev100", "EV100"},
        {"fNumber", "f-number"}, {"FootIk", "Foot IK"},  {"g", "Anisotropy"},
        {"gobo", "Gobo"},        {"ies", "IES profile"}, {"IkTarget", "IK target"},
        {"Ui", "Interface"},     {"ui", "Interface"},    {"radiansPerSecond", "Speed"},
        {"value", "Name"}};
    return kNames;
}

} // namespace

std::string labelOf(std::string_view schemaName, Language language) {
    if (language == Language::Chinese) {
        if (const auto known = chinese().find(schemaName); known != chinese().end()) {
            return std::string(known->second);
        }
    }
    if (const auto known = english().find(schemaName); known != english().end()) {
        return std::string(known->second);
    }
    std::string words;
    for (const char letter : schemaName) {
        const bool upper = letter >= 'A' && letter <= 'Z';
        if (words.empty()) {
            words += static_cast<char>(std::toupper(static_cast<unsigned char>(letter)));
        } else if (upper) {
            words += ' ';
            words += static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
        } else {
            words += letter;
        }
    }
    return words;
}

std::string labelOf(const runtime::Registry& scene, runtime::Entity entity) {
    const auto name = runtime::nameOf(scene, entity);
    return name.empty() ? std::format("Entity {}", entity.index()) : std::string(name);
}

render_2d::UiIcon iconOf(const runtime::Registry& scene, runtime::Entity entity) {
    if (const auto* light = scene.get<runtime::Light>(entity)) {
        switch (light->kind) {
        case runtime::LightKind::Directional:
        case runtime::LightKind::Sun:
            return icons::kSun;
        case runtime::LightKind::Spot:
            return icons::kSpot;
        case runtime::LightKind::Rect:
            return icons::kRect;
        }
    }
    return scene.get<runtime::Model>(entity) != nullptr ? icons::kModel : icons::kEntity;
}

} // namespace kagami::editor
