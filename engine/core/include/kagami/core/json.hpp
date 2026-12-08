// SPDX-License-Identifier: Apache-2.0
#pragma once

// RAII ownership and text conversion over yyjson, shared by the scene readers, the MCP server,
// the cooker and the schema generator. Accessors stay with their callers: each validates its
// own document shape.

#include <kagami/core/error.hpp>

#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace kagami::json {

struct DocDeleter {
    void operator()(yyjson_doc* doc) const noexcept { yyjson_doc_free(doc); }
};
struct MutDocDeleter {
    void operator()(yyjson_mut_doc* doc) const noexcept { yyjson_mut_doc_free(doc); }
};
using Doc = std::unique_ptr<yyjson_doc, DocDeleter>;
using MutDoc = std::unique_ptr<yyjson_mut_doc, MutDocDeleter>;

/// Parses `text`; the error names the byte offset and yyjson's reason.
[[nodiscard]] inline Result<Doc> read(std::string_view text) {
    yyjson_read_err error{};
    // yyjson_read_opts only writes to the input with YYJSON_READ_INSITU, which is not set.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): see above.
    char* data = const_cast<char*>(text.data());
    Doc doc(yyjson_read_opts(data, text.size(), YYJSON_READ_NOFLAG, nullptr, &error));
    if (!doc) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("JSON parse error at byte {}: {}", error.pos, error.msg));
    }
    return doc;
}

/// First key of `object` outside `allowed`, so typos in hand-written files fail loudly.
[[nodiscard]] inline std::optional<std::string>
unknownKey(yyjson_val const* object, std::initializer_list<std::string_view> allowed) {
    yyjson_val const* key = nullptr;
    yyjson_val const* value = nullptr;
    std::size_t index = 0;
    std::size_t max = 0;
    if (!yyjson_is_obj(object)) {
        return std::nullopt; // yyjson_obj_foreach offsets a null key pointer otherwise.
    }
    yyjson_obj_foreach(object, index, max, key, value) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (std::ranges::find(allowed, name) == allowed.end()) {
            return std::string(name);
        }
    }
    return std::nullopt;
}

/// Serializes the document root; empty only when yyjson runs out of memory.
[[nodiscard]] inline std::string write(const yyjson_mut_doc* doc, yyjson_write_flag flags) {
    std::size_t length = 0;
    char* raw = yyjson_mut_write(doc, flags, &length);
    if (raw == nullptr) {
        return {};
    }
    std::string out(raw, length);
    std::free(raw); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): yyjson
                    // allocates with malloc.
    return out;
}

} // namespace kagami::json
