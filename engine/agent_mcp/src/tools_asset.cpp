// SPDX-License-Identifier: Apache-2.0
// Asset import tool (RFC 0006 §3.5, #475): validates source and sandboxed destination path,
// then delegates copying/meta generation/cooking to the host's AssetImportHook.
#include "security.hpp"
#include "tools.hpp"

#include <kagami/core/guid.hpp>

#include <filesystem>
#include <format>
#include <string>
#include <string_view>
#include <system_error>

namespace kagami::agent_mcp {
namespace {

[[nodiscard]] Result<AssetImportResult>
runAssetImport(const SessionTargets& targets, const Policy& policy, const yyjson_val* args) {
    const std::string_view sourceText = json::requireString(args, "source_path");
    const std::filesystem::path source(sourceText);
    std::error_code ec;
    const auto status = std::filesystem::status(source, ec);
    if (ec || status.type() == std::filesystem::file_type::not_found) {
        return makeError(ErrorCode::NotFound,
                         std::format("source_path does not exist: {}", sourceText));
    }
    if (status.type() != std::filesystem::file_type::regular) {
        return makeError(ErrorCode::InvalidArgument,
                         std::format("source_path must be a regular file: {}", sourceText));
    }

    const std::string defaultTarget = source.filename().generic_string();
    const std::string_view requestedTarget =
        json::string(args, "target_path").value_or(defaultTarget);
    const auto resolvedTarget = resolveAssetPath(requestedTarget, policy.projectRoot);
    if (!resolvedTarget) {
        return std::unexpected(resolvedTarget.error());
    }

    bool cook = true;
    if (const yyjson_val* cookVal = yyjson_obj_get(args, "cook"); cookVal != nullptr) {
        cook = yyjson_get_bool(cookVal);
    }

    if (targets.assetImportHook.importAsset == nullptr) {
        return makeError(ErrorCode::Unsupported,
                         "asset_import is unsupported: no asset import hook attached");
    }

    return targets.assetImportHook.importAsset(
        targets.assetImportHook.context,
        AssetImportRequest{.source = source, .targetRelativePath = *resolvedTarget, .cook = cook});
}

} // namespace

ToolOutput Session::importAsset(const ToolCall& call) {
    const auto imported = runAssetImport(targets_, policy_, call.args);
    if (!imported) {
        return toolError(imported.error().message);
    }
    const json::MutDoc doc = json::makeDoc();
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    const std::string guid = toString(imported->guid);
    yyjson_mut_obj_add_strncpy(doc.get(), root, "guid", guid.data(), guid.size());
    yyjson_mut_obj_add_strncpy(doc.get(), root, "relative_path", imported->relativePath.data(),
                               imported->relativePath.size());
    yyjson_mut_obj_add_bool(doc.get(), root, "cooked", imported->cooked);
    if (!imported->cookMessage.empty()) {
        yyjson_mut_obj_add_strncpy(doc.get(), root, "cook_message", imported->cookMessage.data(),
                                   imported->cookMessage.size());
    }
    return toolResult(doc.get(), root);
}

} // namespace kagami::agent_mcp
