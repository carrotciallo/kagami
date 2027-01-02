// SPDX-License-Identifier: Apache-2.0
#include <kagami/core/json.hpp>
#include <kagami/core/log.hpp>
#include <kagami/platform/system.hpp>
#include <kagami/runtime/settings.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <format>
#include <limits>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace kagami::runtime {
namespace {

constexpr std::uint64_t kVersion = 1;
/// More than any game needs.
constexpr std::size_t kMaxBytes = 1U << 20U;

constexpr std::array<std::string_view, 4> kQualities{"low", "medium", "high", "ultra"};
constexpr std::array<std::string_view, 2> kUpscalers{"oidn", "dlss-rr"};

/// One object of the file. Every read keeps `out` unless the file has a good value.
class Group {
public:
    Group(yyjson_val const* root, const char* name)
        : name_(name), object_(yyjson_obj_get(root, name)) {}

    void read(const char* key, bool& out) const {
        if (yyjson_val const* value = find(key); yyjson_is_bool(value)) {
            out = yyjson_get_bool(value);
        } else {
            warn(key, value, "true or false");
        }
    }

    template <std::floating_point T>
    void read(const char* key, T& out, T low, T high) const {
        yyjson_val const* value = find(key);
        const double number = yyjson_get_num(value);
        if (yyjson_is_num(value) && number >= static_cast<double>(low) &&
            number <= static_cast<double>(high)) {
            out = static_cast<T>(number);
        } else {
            warn(key, value, std::format("a number from {} to {}", low, high));
        }
    }

    void read(const char* key, std::string& out) const {
        if (yyjson_val const* value = find(key); yyjson_is_str(value)) {
            out = std::string(yyjson_get_str(value), yyjson_get_len(value));
        } else {
            warn(key, value, "a text");
        }
    }

    [[nodiscard]] yyjson_val const* find(const char* key) const {
        return yyjson_obj_get(object_, key);
    }

    /// Nothing for a field that is not there.
    void warn(const char* key, yyjson_val const* value, std::string_view expected) const {
        if (value != nullptr) {
            logWarn("settings: {}.{} is not {}; the default is used", name_, key, expected);
        }
    }

private:
    const char* name_;
    yyjson_val const* object_;
};

std::string_view stringOf(yyjson_val const* value) {
    return {yyjson_get_str(value), yyjson_get_len(value)};
}

void readWindowSize(const Group& display, std::array<std::uint32_t, 2>& out) {
    yyjson_val const* size = display.find("window_size");
    const auto side = [&](std::size_t index) {
        yyjson_val const* value = yyjson_arr_get(size, index);
        return yyjson_is_uint(value) ? yyjson_get_uint(value) : 0;
    };
    const std::uint64_t width = side(0);
    const std::uint64_t height = side(1);
    if (yyjson_arr_size(size) == 2 && width >= 320 && width <= 16384 && height >= 200 &&
        height <= 16384) {
        out = {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)};
    } else {
        display.warn("window_size", size, "[width, height] from 320 x 200 to 16384 x 16384");
    }
}

/// `names` holds a name for each enumerator, in their order.
template <typename Enum>
void readName(const Group& group, const char* key, std::span<const std::string_view> names,
              std::string_view expected, Enum& out) {
    yyjson_val const* value = group.find(key);
    const std::string_view name = yyjson_is_str(value) ? stringOf(value) : std::string_view{};
    const auto found = std::ranges::find(names, name);
    if (found != names.end()) {
        out = static_cast<Enum>(found - names.begin());
    } else {
        group.warn(key, value, expected);
    }
}

void readValues(const Group& game, std::map<std::string, double, std::less<>>& out) {
    yyjson_val const* values = game.find("values");
    if (!yyjson_is_obj(values)) {
        game.warn("values", values, "an object");
        return;
    }
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    yyjson_obj_foreach(values, index, max, key, value) {
        if (yyjson_is_num(value)) {
            out.insert_or_assign(std::string(stringOf(key)), yyjson_get_num(value));
        } else {
            game.warn("values", value, "an object of numbers");
        }
    }
}

std::optional<std::vector<Binding>> bindingsOf(yyjson_val const* list) {
    if (!yyjson_is_arr(list)) {
        return std::nullopt;
    }
    std::vector<Binding> out;
    for (std::size_t i = 0; i < yyjson_arr_size(list); ++i) {
        yyjson_val const* item = yyjson_arr_get(list, i);
        const auto binding = parseBinding(yyjson_is_str(item) ? stringOf(item) : "");
        if (!binding) {
            return std::nullopt;
        }
        out.push_back(*binding);
    }
    return out;
}

/// An action with a binding that nobody understands keeps all of its defaults.
void readBindings(const Group& input, BindingOverrides& out) {
    yyjson_val const* actions = input.find("bindings");
    if (!yyjson_is_obj(actions)) {
        input.warn("bindings", actions, "an object");
        return;
    }
    std::size_t index = 0;
    std::size_t max = 0;
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    yyjson_obj_foreach(actions, index, max, key, value) {
        const std::string action(stringOf(key));
        if (auto bindings = bindingsOf(value)) {
            out.insert_or_assign(action, std::move(*bindings));
        } else {
            input.warn(std::format("bindings.{}", action).c_str(), value, "a list of inputs");
        }
    }
}

} // namespace

renderer::Upscaling upscalingOf(float renderScale, float frameRate,
                                renderer::Upscaler upscaler) noexcept {
    // Of the time of a frame: the budget of the graphics queue leaves room for the spread of the
    // frames (docs/rendering.md §7.3).
    constexpr float kFrameShare = 0.855F;
    if (renderScale == 1.0F && upscaler == renderer::Upscaler::Oidn) {
        return renderer::NativeSurfaces{};
    }
    if (renderScale != 0.0F) {
        return renderer::Upscale{.renderScale = renderScale, .upscaler = upscaler};
    }
    return renderer::FitMemory{.frameBudgetMs = kFrameShare * 1000.0F / frameRate,
                               .upscaler = upscaler};
}

std::string settingsJson(const Settings& s) {
    const json::MutDoc doc(yyjson_mut_doc_new(nullptr));
    yyjson_mut_doc* d = doc.get();
    yyjson_mut_val* root = yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d, root);
    yyjson_mut_obj_add_uint(d, root, "version", kVersion);

    yyjson_mut_val* display = yyjson_mut_obj_add_obj(d, root, "display");
    yyjson_mut_obj_add_bool(d, display, "fullscreen", s.fullscreen);
    yyjson_mut_val* size = yyjson_mut_obj_add_arr(d, display, "window_size");
    for (const std::uint32_t side : s.windowSize) {
        yyjson_mut_arr_add_uint(d, size, side);
    }
    yyjson_mut_obj_add_bool(d, display, "hdr", s.hdr);
    yyjson_mut_obj_add_float(d, display, "paper_white_nits", s.paperWhiteNits);
    yyjson_mut_obj_add_bool(d, display, "vsync", s.vsync);
    yyjson_mut_obj_add_bool(d, display, "frame_generation", s.frameGeneration);

    yyjson_mut_val* graphics = yyjson_mut_obj_add_obj(d, root, "graphics");
    const std::string_view quality = kQualities.at(static_cast<std::size_t>(s.quality));
    yyjson_mut_obj_add_strn(d, graphics, "quality", quality.data(), quality.size());
    yyjson_mut_obj_add_float(d, graphics, "render_scale", s.renderScale);
    yyjson_mut_obj_add_float(d, graphics, "frame_rate", s.frameRate);
    const std::string_view upscaler = kUpscalers.at(static_cast<std::size_t>(s.upscaler));
    yyjson_mut_obj_add_strn(d, graphics, "upscaler", upscaler.data(), upscaler.size());

    yyjson_mut_val* audio = yyjson_mut_obj_add_obj(d, root, "audio");
    yyjson_mut_obj_add_float(d, audio, "master", s.volumes.master);
    yyjson_mut_obj_add_float(d, audio, "music", s.volumes.music);
    yyjson_mut_obj_add_float(d, audio, "effects", s.volumes.effects);
    yyjson_mut_obj_add_float(d, audio, "voice", s.volumes.voice);

    // Keys are not copied: the maps outlive the document.
    yyjson_mut_val* game = yyjson_mut_obj_add_obj(d, root, "game");
    yyjson_mut_obj_add_strncpy(d, game, "locale", s.locale.data(), s.locale.size());
    yyjson_mut_val* values = yyjson_mut_obj_add_obj(d, game, "values");
    for (const auto& [name, value] : s.values) {
        yyjson_mut_obj_add(values, yyjson_mut_strn(d, name.data(), name.size()),
                           yyjson_mut_double(d, value));
    }

    yyjson_mut_val* input = yyjson_mut_obj_add_obj(d, root, "input");
    yyjson_mut_val* bindings = yyjson_mut_obj_add_obj(d, input, "bindings");
    for (const auto& [action, list] : s.bindings) {
        yyjson_mut_val* texts = yyjson_mut_arr(d);
        for (const Binding& binding : list) {
            const std::string text = bindingText(binding);
            yyjson_mut_arr_add_strncpy(d, texts, text.data(), text.size());
        }
        yyjson_mut_obj_add(bindings, yyjson_mut_strn(d, action.data(), action.size()), texts);
    }
    return json::write(d, YYJSON_WRITE_PRETTY_TWO_SPACES | YYJSON_WRITE_NEWLINE_AT_END);
}

Result<Settings> parseSettings(std::string_view text) {
    const auto doc = json::read(text);
    if (!doc) {
        return std::unexpected(doc.error());
    }
    yyjson_val const* root = yyjson_doc_get_root(doc->get());
    yyjson_val const* version = yyjson_obj_get(root, "version");
    if (!yyjson_is_uint(version) || yyjson_get_uint(version) == 0) {
        return makeError(ErrorCode::InvalidArgument, "the settings have no version");
    }
    if (yyjson_get_uint(version) > kVersion) {
        return makeError(ErrorCode::Unsupported,
                         std::format("the settings have the version {}, this program knows {}",
                                     yyjson_get_uint(version), kVersion));
    }
    Settings out;
    const Group display(root, "display");
    display.read("fullscreen", out.fullscreen);
    readWindowSize(display, out.windowSize);
    display.read("hdr", out.hdr);
    display.read("paper_white_nits", out.paperWhiteNits, 80.0F, 500.0F);
    display.read("vsync", out.vsync);
    display.read("frame_generation", out.frameGeneration);

    const Group graphics(root, "graphics");
    readName(graphics, "quality", kQualities, "low, medium, high or ultra", out.quality);
    float scale = out.renderScale;
    graphics.read("render_scale", scale, 0.0F, 1.0F);
    out.renderScale = scale == 0.0F ? 0.0F : std::max(scale, 0.5F);
    graphics.read("frame_rate", out.frameRate, 30.0F, 240.0F);
    readName(graphics, "upscaler", kUpscalers, "oidn or dlss-rr", out.upscaler);

    const Group audio(root, "audio");
    audio.read("master", out.volumes.master, 0.0F, 1.0F);
    audio.read("music", out.volumes.music, 0.0F, 1.0F);
    audio.read("effects", out.volumes.effects, 0.0F, 1.0F);
    audio.read("voice", out.volumes.voice, 0.0F, 1.0F);

    const Group game(root, "game");
    game.read("locale", out.locale);
    readValues(game, out.values);
    readBindings(Group(root, "input"), out.bindings);
    return out;
}

Settings loadSettings(const std::filesystem::path& path) {
    std::error_code sizeError;
    const std::uintmax_t fileSize = std::filesystem::file_size(path, sizeError);
    Result<Settings> settings = makeError(ErrorCode::InvalidArgument,
                                          std::format("settings file exceeds {} bytes", kMaxBytes));
    if (sizeError || fileSize <= kMaxBytes) {
        const auto bytes = platform::readFile(path);
        if (!bytes) {
            if (bytes.error().code != ErrorCode::NotFound) {
                logWarn("settings: {}", bytes.error().message);
            }
            return {};
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as text
        const std::string_view text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        settings = parseSettings(text);
    }
    if (settings) {
        return std::move(*settings);
    }
    std::filesystem::path aside = path;
    aside.replace_extension(".bad.json");
    std::error_code error;
    std::filesystem::rename(path, aside, error);
    logWarn("settings: {}. The game starts with its defaults, and the file is {}",
            settings.error().message, error ? "left alone" : "now " + aside.string());
    return {};
}

Result<void> saveSettings(const std::filesystem::path& path, const Settings& settings) {
    const std::string text = settingsJson(settings);
    return platform::writeFileAtomic(path, std::as_bytes(std::span(text)),
                                     platform::Durability::Disk);
}

} // namespace kagami::runtime
