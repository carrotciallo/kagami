// SPDX-License-Identifier: Apache-2.0
#pragma once

// RAII helpers over yyjson for the scene readers and writers.

#include <kagami/core/error.hpp>

#include <yyjson.h>

#include <cstdlib>
#include <format>
#include <memory>
#include <string>
#include <string_view>

namespace kagami::runtime::json {

struct DocDeleter {
    void operator()(yyjson_doc* doc) const noexcept { yyjson_doc_free(doc); }
};
struct MutDocDeleter {
    void operator()(yyjson_mut_doc* doc) const noexcept { yyjson_mut_doc_free(doc); }
};
using Doc = std::unique_ptr<yyjson_doc, DocDeleter>;
using MutDoc = std::unique_ptr<yyjson_mut_doc, MutDocDeleter>;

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

/// Pretty-printed document text with a trailing newline.
[[nodiscard]] inline std::string write(yyjson_mut_doc const* doc) {
    std::size_t length = 0;
    char* raw = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY_TWO_SPACES, &length);
    if (raw == nullptr) {
        return {};
    }
    std::string out(raw, length);
    std::free(raw); // NOLINT(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory): yyjson
                    // allocates with malloc.
    out.push_back('\n');
    return out;
}

} // namespace kagami::runtime::json
