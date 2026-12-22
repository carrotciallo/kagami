// SPDX-License-Identifier: Apache-2.0
#include <kagami/render_2d/frame_uploads.hpp>

#include <algorithm>
#include <bit>

namespace kagami::render_2d {
namespace {

constexpr std::uint64_t kMinBufferBytes = std::uint64_t{64} << 10U;

} // namespace

FrameUploads::~FrameUploads() {
    for (const Frame& frame : frames_) {
        device_->destroyBuffer(frame.buffer);
    }
}

Result<rhi::BufferHandle> FrameUploads::reserve(std::uint64_t size) {
    Frame& frame = frames_.at(device_->frameIndex() % frames_.size());
    if (frame.capacity >= size) {
        return frame.buffer;
    }
    const std::uint64_t capacity = std::bit_ceil(std::max(size, kMinBufferBytes));
    auto buffer = device_->createBuffer(
        rhi::BufferDesc{.size = capacity,
                        .usage = rhi::BufferUsage::Storage | rhi::BufferUsage::TransferSrc,
                        .location = rhi::MemoryLocation::Upload,
                        .category = rhi::MemoryCategory::Staging,
                        .debugName = debugName_});
    if (!buffer) {
        return buffer;
    }
    device_->destroyBuffer(frame.buffer);
    frame = {.buffer = *buffer, .capacity = capacity};
    return buffer;
}

} // namespace kagami::render_2d
