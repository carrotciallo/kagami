// SPDX-License-Identifier: Apache-2.0
#pragma once

// Shared external-editor command-line resolution (used by both POSIX and Win32 process backends).

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace kagami::platform::detail {

struct EditorInvocation {
    std::filesystem::path program;
    std::vector<std::string> args;
};

/// Splits an editor command line (from an environment variable) into argv tokens, honoring
/// single and double quotes.
[[nodiscard]] inline std::vector<std::string> splitCommandLine(std::string_view command) {
    std::vector<std::string> tokens;
    std::string current;
    bool inToken = false;
    char quote = '\0';
    for (std::size_t i = 0; i < command.size(); ++i) {
        const char ch = command[i];
        if (quote != '\0') {
            if (ch == quote) {
                quote = '\0';
            } else if (quote == '"' && ch == '\\' && i + 1 < command.size() &&
                       (command[i + 1] == '"' || command[i + 1] == '\\')) {
                current += command[++i];
            } else {
                current += ch;
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            quote = ch;
            inToken = true;
            continue;
        }
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            if (inToken) {
                tokens.push_back(std::move(current));
                current.clear();
                inToken = false;
            }
            continue;
        }
        current += ch;
        inToken = true;
    }
    if (inToken) {
        tokens.push_back(std::move(current));
    }
    return tokens;
}

[[nodiscard]] inline std::string lowercaseStem(const std::filesystem::path& program) {
    std::string stem = program.stem().string();
    std::ranges::transform(stem, stem.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return stem;
}

[[nodiscard]] inline std::string formatLocation(const std::string& file, std::uint32_t line,
                                                std::uint32_t column) {
    return column > 0 ? std::format("{}:{}:{}", file, line, column)
                      : std::format("{}:{}", file, line);
}

inline void appendEditorLocationArgs(std::string_view stem, const std::string& fileStr,
                                     std::uint32_t line, std::uint32_t column,
                                     std::vector<std::string>& args) {
    constexpr std::array<std::string_view, 5> kGotoEditors{"code", "code-insiders", "codium",
                                                           "cursor", "windsurf"};
    constexpr std::array<std::string_view, 5> kColonEditors{"zed", "zeditor", "hx", "helix",
                                                            "subl"};
    constexpr std::array<std::string_view, 3> kViEditors{"nvim", "vim", "vi"};
    constexpr std::array<std::string_view, 3> kPlusEditors{"nano", "emacs", "emacsclient"};

    if (line == 0) {
        args.push_back(fileStr);
        return;
    }
    if (std::ranges::contains(kGotoEditors, stem)) {
        args.emplace_back("--goto");
        args.push_back(formatLocation(fileStr, line, column));
    } else if (std::ranges::contains(kColonEditors, stem)) {
        args.push_back(formatLocation(fileStr, line, column));
    } else if (std::ranges::contains(kViEditors, stem)) {
        args.push_back(column > 0 ? std::format("+call cursor({},{})", line, column)
                                  : std::format("+{}", line));
        args.push_back(fileStr);
    } else if (std::ranges::contains(kPlusEditors, stem)) {
        args.push_back(column > 0 ? std::format("+{}:{}", line, column) : std::format("+{}", line));
        args.push_back(fileStr);
    } else if (stem == "kate") {
        args.emplace_back("--line");
        args.push_back(std::to_string(line));
        if (column > 0) {
            args.emplace_back("--column");
            args.push_back(std::to_string(column));
        }
        args.push_back(fileStr);
    } else {
        args.push_back(fileStr);
    }
}

/// Builds the command and arguments to open `file` at `line`/`column` with `editorCommand`.
[[nodiscard]] inline std::optional<EditorInvocation>
buildEditorInvocation(std::string_view editorCommand, const std::filesystem::path& file,
                      std::uint32_t line, std::uint32_t column) {
    std::vector<std::string> tokens = splitCommandLine(editorCommand);
    if (tokens.empty()) {
        return std::nullopt;
    }
    EditorInvocation out;
    out.program = std::filesystem::path(tokens.front());
    out.args.assign(std::make_move_iterator(tokens.begin() + 1),
                    std::make_move_iterator(tokens.end()));
    appendEditorLocationArgs(lowercaseStem(out.program), file.string(), line, column, out.args);
    return out;
}

} // namespace kagami::platform::detail
