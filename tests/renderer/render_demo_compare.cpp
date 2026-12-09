// SPDX-License-Identifier: Apache-2.0
#include "ldr_flip.hpp"

#include <kagami/platform/system.hpp>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <span>
#include <string>
#include <vector>

namespace {

struct Ppm {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> pixels;
};

kagami::Result<Ppm> readPpm(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary | std::ios::ate);
    if (!stream) {
        return kagami::makeError(kagami::ErrorCode::Io, "cannot open " + path.string());
    }
    const auto length = stream.tellg();
    stream.seekg(0);
    std::string magic;
    unsigned maximum = 0;
    Ppm image;
    stream >> magic >> image.width >> image.height >> maximum;
    const int separator = stream.get();
    if (separator == '\r' && stream.peek() == '\n') {
        stream.get();
    }
    const auto header = stream.tellg();
    const std::uint64_t count = std::uint64_t{image.width} * image.height;
    // Only the demo's binary RGB8 P6 format is accepted; validate its whole payload once.
    if (!stream || magic != "P6" || maximum != 255 || image.width == 0 || image.height == 0 ||
        (separator != '\n' && separator != '\r' && separator != ' ' && separator != '\t') ||
        count > std::numeric_limits<std::size_t>::max() / 3 || header > length ||
        count != static_cast<std::uint64_t>(length - header) / 3 || (length - header) % 3 != 0) {
        return kagami::makeError(kagami::ErrorCode::InvalidArgument,
                                 "expected demo RGB8 P6 header and exact payload: " +
                                     path.string());
    }
    image.pixels.resize(static_cast<std::size_t>(count) * 3);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): byte I/O via char.
    stream.read(reinterpret_cast<char*>(image.pixels.data()),
                static_cast<std::streamsize>(image.pixels.size()));
    if (!stream) {
        return kagami::makeError(kagami::ErrorCode::Io, "cannot read " + path.string());
    }
    return image;
}

kagami::Result<void> writeErrorMap(const std::filesystem::path& path, const Ppm& image,
                                   std::span<const float> errors) {
    const std::string header =
        "P6\n" + std::to_string(image.width) + " " + std::to_string(image.height) + "\n255\n";
    std::vector<std::byte> bytes;
    bytes.reserve(header.size() + (errors.size() * 3));
    const auto headerBytes = std::as_bytes(std::span(header));
    bytes.insert(bytes.end(), headerBytes.begin(), headerBytes.end());
    for (const float error : errors) {
        const auto value = static_cast<std::byte>((error * 255.0F) + 0.5F);
        bytes.insert(bytes.end(), 3, value); // Grayscale: black=0, white=1, no display transfer.
    }
    return kagami::platform::writeFileAtomic(path, bytes);
}

kagami::Result<void> run(const char* referencePath, const char* candidatePath,
                         const char* errorPath) {
    const auto reference = readPpm(referencePath);
    if (!reference) {
        return std::unexpected(reference.error());
    }
    const auto candidate = readPpm(candidatePath);
    if (!candidate) {
        return std::unexpected(candidate.error());
    }
    namespace flip = kagami::test::ldr_flip;
    const auto result = flip::compare(
        {reference->width, reference->height, std::span<const std::uint8_t>(reference->pixels)},
        {candidate->width, candidate->height, std::span<const std::uint8_t>(candidate->pixels)});
    if (!result) {
        return std::unexpected(result.error());
    }
    constexpr double kMeanLimit = 0.01;
    constexpr float kP95Limit = 0.05F;
    std::cout << std::format(
        "LDR-FLIP (67 ppd): mean {:.9f} (limit {:.3f}), p95 {:.9f} (limit {:.3f})\n", result->mean,
        kMeanLimit, result->p95, kP95Limit);
    if (result->mean <= kMeanLimit && result->p95 <= kP95Limit) {
        return {};
    }
    if (const auto written = writeErrorMap(errorPath, *candidate, result->error); !written) {
        return written;
    }
    return kagami::makeError(kagami::ErrorCode::InvalidArgument,
                             "render demo exceeded FLIP limits; error map: " +
                                 std::string(errorPath));
}

} // namespace

int main(int argc, char** argv) {
    const std::span<char*> arguments(argv, static_cast<std::size_t>(argc));
    if (arguments.size() != 4) {
        std::cerr << "usage: kagami_render_demo_compare reference.ppm candidate.ppm "
                     "/tmp/kagami-*/error.ppm\n";
        return 1;
    }
    try {
        const auto result = run(arguments[1], arguments[2], arguments[3]);
        if (!result) {
            std::cerr << result.error().message << '\n';
            return 1;
        }
        return 0;
    } catch (const std::exception& error) {
        static_cast<void>(std::fputs(error.what(), stderr));
        static_cast<void>(std::fputc('\n', stderr));
        return 1;
    }
}
