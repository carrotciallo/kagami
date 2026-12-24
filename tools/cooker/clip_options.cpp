// SPDX-License-Identifier: Apache-2.0
#include "clip_options.hpp"

#include "json_members.hpp"

#include <algorithm>
#include <cstddef>
#include <format>
#include <utility>

namespace kagami::cooker {
namespace {

/// Script events are as long as the names of messages.
constexpr std::size_t kMaxEventName = 31;
constexpr std::size_t kMaxEvents = 64;

[[nodiscard]] Result<animation::ClipEvent> parseEvent(yyjson_val const* json, std::string path) {
    Members m(json, path, {"time", "name"});
    animation::ClipEvent event{.seconds = m.number("time", -1.0F),
                               .name = std::string(m.text("name"))};
    if (auto valid = m.result(); !valid) {
        return std::unexpected(valid.error());
    }
    if (!(event.seconds >= 0.0F) || event.name.empty() || event.name.size() > kMaxEventName ||
        event.name.contains('\0')) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("{}: needs a time of at least 0 and a name of 1 to {} bytes",
                                     path, kMaxEventName));
    }
    return event;
}

} // namespace

Result<std::vector<ClipOptions>> parseClipOptions(yyjson_val const* clips) {
    std::vector<ClipOptions> out;
    if (clips == nullptr) {
        return out;
    }
    if (!yyjson_is_obj(clips)) {
        return makeError(ErrorCode::InvalidArgument, "clips: expected an object by clip name");
    }
    std::size_t index = 0;
    std::size_t count = 0;
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    yyjson_obj_foreach(clips, index, count, key, value) {
        ClipOptions options{.clip = std::string(yyjson_get_str(key), yyjson_get_len(key))};
        const std::string path = std::format("clips.{}", options.clip);
        Members m(value, path, {"events", "rootMotion"});
        options.rootJoint = m.text("rootMotion");
        if (auto valid = m.result(); !valid) {
            return std::unexpected(valid.error());
        }
        yyjson_val const* events = yyjson_obj_get(value, "events");
        if ((events != nullptr && !yyjson_is_arr(events)) || yyjson_arr_size(events) > kMaxEvents) {
            return makeError(ErrorCode::InvalidArgument,
                             std::format("{}.events: a list of at most {}", path, kMaxEvents));
        }
        for (std::size_t i = 0; i < yyjson_arr_size(events); ++i) {
            auto event =
                parseEvent(yyjson_arr_get(events, i), std::format("{}.events[{}]", path, i));
            if (!event) {
                return std::unexpected(event.error());
            }
            options.events.push_back(std::move(*event));
        }
        std::ranges::stable_sort(options.events, {}, &animation::ClipEvent::seconds);
        out.push_back(std::move(options));
    }
    return out;
}

} // namespace kagami::cooker
