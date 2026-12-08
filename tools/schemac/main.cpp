// SPDX-License-Identifier: Apache-2.0
// kagami_schemac: generates C++ headers, Slang mirrors and JSON Schemas from the schema files
// (docs/data_model.md §1).
//
//   kagami_schemac [--check] --root <repository> <schema.json>...
//
// Schema paths and the outputs they name are relative to --root. Without --check, changed
// outputs are rewritten (unchanged files keep their timestamps). With --check nothing is
// written; any output that differs from what would be generated fails the run (drift test).

#include "model.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::string readText(const fs::path& path) {
    // Text mode normalizes Windows CRLF checkouts to the generator’s canonical LF output.
    std::ifstream stream(path);
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

/// Returns false when the output differs (check) or cannot be written.
bool handle(const fs::path& root, const std::string& relative, const std::string& text,
            bool check) {
    const fs::path path = root / relative;
    const bool same = fs::exists(path) && readText(path) == text;
    if (same) {
        return true;
    }
    if (check) {
        std::cerr << "schemac: " << relative << " is out of date; regenerate with the "
                  << "kagami_schema target\n";
        return false;
    }
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream << text;
    if (!stream) {
        std::cerr << "schemac: cannot write " << relative << '\n';
        return false;
    }
    std::cout << "schemac: wrote " << relative << '\n';
    return true;
}

} // namespace

int main(int argc, char** argv) {
    const std::span<char*> args(argv, static_cast<std::size_t>(argc));
    bool check = false;
    fs::path root;
    std::vector<fs::path> files;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--check") {
            check = true;
        } else if (arg == "--root" && i + 1 < args.size()) {
            root = args[++i];
        } else {
            files.emplace_back(arg);
        }
    }
    if (root.empty() || files.empty()) {
        std::cerr << "usage: kagami_schemac [--check] --root <repository> <schema.json>...\n";
        return 2;
    }
    auto model = kagami::schemac::loadModel(root, files);
    if (!model) {
        std::cerr << "schemac: " << model.error().message << '\n';
        return 1;
    }
    bool ok = true;
    for (const kagami::schemac::Schema& schema : model->schemas) {
        ok &= handle(root, schema.outputs.cpp, kagami::schemac::emitCpp(schema), check);
        if (!schema.outputs.slang.empty()) {
            ok &= handle(root, schema.outputs.slang, kagami::schemac::emitSlang(schema), check);
        }
        if (!schema.outputs.jsonSchema.empty()) {
            ok &= handle(root, schema.outputs.jsonSchema, kagami::schemac::emitJsonSchema(schema),
                         check);
        }
        if (!schema.outputs.mcp.empty()) {
            ok &= handle(root, schema.outputs.mcp, kagami::schemac::emitMcpSchemas(schema), check);
        }
    }
    return ok ? 0 : 1;
}
