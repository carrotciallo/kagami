// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/core/error.hpp>
#include <kagami/rhi/device.hpp>

#include <array>
#include <cstdint>
#include <string_view>

namespace kagami::render_2d {

/// One mapped buffer per frame in flight, for shader reads by address and copies to textures.
class FrameUploads {
public:
    /// The device outlives the uploads; `debugName` is a string literal.
    FrameUploads(rhi::Device& device, std::string_view debugName)
        : device_(&device), debugName_(debugName) {}
    ~FrameUploads();
    FrameUploads(const FrameUploads&) = delete;
    FrameUploads& operator=(const FrameUploads&) = delete;
    FrameUploads(FrameUploads&&) = delete;
    FrameUploads& operator=(FrameUploads&&) = delete;

    /// The current device frame's buffer, grown to at least `size` bytes; its contents are
    /// undefined. Call at most once per device frame.
    [[nodiscard]] Result<rhi::BufferHandle> reserve(std::uint64_t size);

private:
    struct Frame {
        rhi::BufferHandle buffer;
        std::uint64_t capacity = 0;
    };
    rhi::Device* device_;
    std::string_view debugName_;
    std::array<Frame, rhi::kFramesInFlight> frames_;
};

} // namespace kagami::render_2d
