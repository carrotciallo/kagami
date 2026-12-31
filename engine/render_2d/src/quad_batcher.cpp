// SPDX-License-Identifier: Apache-2.0

#include <kagami/core/assert.hpp>
#include <kagami/render_2d/quad_batcher.hpp>
#include <kagami/render_2d/ui.hpp>
#include <kagami/rhi/spirv.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

namespace kagami::render_2d {
namespace {

constexpr rhi::Format kTargetFormat = rhi::Format::Rgba16Float;
constexpr std::size_t kMaxQuads =
    std::size_t{rhi::kMaxMeshTaskGroupsX} * std::size_t{gpu::kUiQuadsPerGroup};
constexpr std::size_t kMaxClips = std::size_t{1} << 24U; // UiQuad::kindClip bits 8-31
constexpr float kUnbounded = std::numeric_limits<float>::max();
/// Between frames, glyph pages and images wait for the fragment shader to read them.
constexpr rg::ResourceState kPageRead{.access = rg::Access::SampledRead,
                                      .stages = rg::ShaderStages::Fragment};
constexpr gpu::UiClip kNoClip{.min = {-kUnbounded, -kUnbounded}, .max = {kUnbounded, kUnbounded}};

} // namespace

Result<std::unique_ptr<QuadBatcher>>
QuadBatcher::create(rhi::Device& device, std::string_view shaderDirectory, GlyphAtlas* glyphs) {
    const auto mesh = rhi::loadSpirv(shaderDirectory, "ui_quads_uiMeshMain");
    if (!mesh) {
        return std::unexpected(mesh.error());
    }
    const auto fragment = rhi::loadSpirv(shaderDirectory, "ui_quads_uiFragmentMain");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    std::unique_ptr<QuadBatcher> batcher(new QuadBatcher(device, glyphs));
    constexpr std::array kFormats{kTargetFormat};
    constexpr std::array kBlend{rhi::ColorBlend::PremultipliedOver};
    auto pipeline = device.createMeshPipeline(
        rhi::MeshPipelineDesc{.mesh = {.spirv = *mesh, .entryPoint = "uiMeshMain"},
                              .fragment = {.spirv = *fragment, .entryPoint = "uiFragmentMain"},
                              .colorFormats = kFormats,
                              .colorBlend = kBlend,
                              .debugName = "ui_quads"});
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    batcher->pipeline_ = *pipeline;
    auto sampler =
        device.createSampler(rhi::SamplerDesc{.addressU = rhi::AddressMode::ClampToEdge,
                                              .addressV = rhi::AddressMode::ClampToEdge,
                                              .addressW = rhi::AddressMode::ClampToEdge});
    if (!sampler) {
        return std::unexpected(sampler.error());
    }
    batcher->sampler_ = *sampler;
    batcher->clear();
    return batcher;
}

QuadBatcher::~QuadBatcher() {
    for (const Page& page : pages_) {
        device_->destroyTexture(page.texture);
    }
    device_->destroySampler(sampler_);
    device_->destroyPipeline(pipeline_);
}

void QuadBatcher::clear() {
    quads_.clear();
    clips_.assign(1, kNoClip);
    clip_ = 0;
    setGroup(0.0F, 1.0F);
    if (glyphs_ != nullptr) {
        glyphs_->beginFrame();
    }
}

void QuadBatcher::setClip(const std::optional<UiRect>& rect) {
    if (!rect) {
        clip_ = 0;
        return;
    }
    KAGAMI_ASSERT(clips_.size() < kMaxClips, "too many UI clip rectangles");
    clip_ = static_cast<std::uint32_t>(clips_.size());
    const float y = rect->y + groupOffset_;
    clips_.push_back(
        gpu::UiClip{.min = {rect->x, y}, .max = {rect->x + rect->width, y + rect->height}});
}

void QuadBatcher::setGroup(float offsetY, float opacity) {
    groupOffset_ = offsetY;
    groupOpacity_ = opacity;
}

void QuadBatcher::add(const UiRect& rect, gpu::UiQuad quad, std::uint32_t kind) {
    // The shader touches every pixel a quad reaches into, so an empty one would still draw.
    if (rect.width <= 0.0F || rect.height <= 0.0F) {
        return;
    }
    KAGAMI_ASSERT(quads_.size() < kMaxQuads, "too many UI quads for one draw");
    quad.position = {rect.x, rect.y + groupOffset_};
    quad.size = {rect.width, rect.height};
    quad.kindClip = kind | (clip_ << 8U);
    const auto alpha = static_cast<float>(quad.color & 0xFFU) * groupOpacity_;
    quad.color = (quad.color & ~0xFFU) | static_cast<std::uint32_t>(std::lround(alpha));
    quads_.push_back(quad);
}

void QuadBatcher::solid(const UiRect& rect, std::uint32_t color) {
    add(rect, gpu::UiQuad{.color = color}, gpu::kUiSolid);
}

void QuadBatcher::rounded(const UiRect& rect, float radius, std::uint32_t color,
                          float borderWidth) {
    add(rect, gpu::UiQuad{.uv0 = {radius, 0.0F}, .color = color, .param = borderWidth},
        gpu::kUiRounded);
}

void QuadBatcher::shadow(const UiRect& rect, float radius, float blur, std::uint32_t color) {
    if (rect.width <= 0.0F || rect.height <= 0.0F) {
        return;
    }
    const float sigma = std::max(blur * 0.5F, 0.25F);
    const float reach = gpu::kUiShadowReach * sigma;
    add({rect.x - reach, rect.y - reach, rect.width + (2.0F * reach), rect.height + (2.0F * reach)},
        gpu::UiQuad{.uv0 = {radius, sigma}, .color = color}, gpu::kUiShadow);
}

void QuadBatcher::gradient(const UiRect& rect, float radius, const UiGradient& colors) {
    // A float holds 24 bits exactly.
    const auto rgb = [](std::uint32_t color) { return static_cast<float>(color >> 8U); };
    add(rect,
        gpu::UiQuad{.uv0 = {rgb(colors.topRight), rgb(colors.bottomLeft)},
                    .uv1 = {rgb(colors.bottomRight), 0.0F},
                    .color = colors.topLeft,
                    .param = radius},
        gpu::kUiGradient);
}

void QuadBatcher::line(float fromX, float fromY, float toX, float toY, float width,
                       std::uint32_t color) {
    const float reach = (width * 0.5F) + 1.0F;
    const float left = std::min(fromX, toX) - reach;
    const float top = std::min(fromY, toY) - reach;
    add({left, top, std::max(fromX, toX) + reach - left, std::max(fromY, toY) + reach - top},
        gpu::UiQuad{.uv0 = {fromX, fromY + groupOffset_},
                    .uv1 = {toX, toY + groupOffset_},
                    .color = color,
                    .param = width},
        gpu::kUiLine);
}

void QuadBatcher::image(const UiRect& rect, rhi::TextureHandle texture, const UiRect& uv,
                        std::uint32_t color) {
    add(rect,
        gpu::UiQuad{.uv0 = {uv.x, uv.y},
                    .uv1 = {uv.x + uv.width, uv.y + uv.height},
                    .color = color,
                    .texture = device_->sampledIndex(texture)},
        gpu::kUiImage);
}

void QuadBatcher::addGlyph(const LayoutGlyph& glyph, float x, float baseline, gpu::UiQuad quad,
                           std::uint32_t kind) {
    const AtlasGlyph* entry = glyphs_->find(glyph.glyph.font, glyph.glyph.glyph);
    if (entry == nullptr || entry->rect.width == 0) {
        return;
    }
    const float scale = glyph.style.pixelSize / glyphs_->desc().emSize;
    const auto pageSize = static_cast<float>(glyphs_->desc().pageSize);
    const gpu::Float2 texel{static_cast<float>(entry->rect.x), static_cast<float>(entry->rect.y)};
    const gpu::Float2 size{static_cast<float>(entry->rect.width),
                           static_cast<float>(entry->rect.height)};
    // From the first to the last texel center.
    quad.uv0 = {(texel.x + 0.5F) / pageSize, (texel.y + 0.5F) / pageSize};
    quad.uv1 = {(texel.x + size.x - 0.5F) / pageSize, (texel.y + size.y - 0.5F) / pageSize};
    quad.texture = entry->page;
    add({x + glyph.glyph.x + ((entry->left + 0.5F) * scale),
         baseline + glyph.glyph.y + ((entry->top + 0.5F) * scale), (size.x - 1.0F) * scale,
         (size.y - 1.0F) * scale},
        quad, kind);
}

void QuadBatcher::addUnderlines(const TextLayoutLine& line, float x, float baseline) {
    const std::span<const LayoutGlyph> glyphs = line.glyphs;
    for (std::size_t i = 0; i < glyphs.size();) {
        const TextStyle style = glyphs[i].style;
        std::size_t end = i + 1;
        // One quad per run of a style, so neighboring glyphs leave no seam.
        while (end < glyphs.size() && glyphs[end].style.underline == style.underline &&
               glyphs[end].style.color == style.color &&
               glyphs[end].style.pixelSize == style.pixelSize) {
            ++end;
        }
        if (style.underline) {
            // Marks sit at an offset from the pen, so the outer glyphs need not be the first and
            // last.
            float left = glyphs[i].glyph.x;
            float right = left;
            for (const LayoutGlyph& glyph : glyphs.subspan(i, end - i)) {
                left = std::min(left, glyph.glyph.x);
                right = std::max(right, glyph.glyph.x + glyph.glyph.advance);
            }
            const float thickness = std::max(std::round(style.pixelSize / 16.0F), 1.0F);
            solid({x + left, baseline + std::ceil(style.pixelSize * 0.1F), right - left, thickness},
                  style.color);
        }
        i = end;
    }
}

void QuadBatcher::text(const TextLayout& layout, float x, float y) {
    KAGAMI_ASSERT(glyphs_ != nullptr, "text needs a glyph atlas");
    for (const TextLayoutLine& line : layout.lines) {
        const float baseline = std::round(y + line.baselineY);
        addUnderlines(line, x, baseline);
        for (const LayoutGlyph& glyph : line.glyphs) {
            addGlyph(glyph, x, baseline, {.color = glyph.style.color}, gpu::kUiMsdf);
        }
    }
}

void QuadBatcher::textOutline(const TextLayout& layout, float x, float y, std::uint32_t color,
                              float width) {
    KAGAMI_ASSERT(glyphs_ != nullptr, "text needs a glyph atlas");
    for (const TextLayoutLine& line : layout.lines) {
        const float baseline = std::round(y + line.baselineY);
        for (const LayoutGlyph& glyph : line.glyphs) {
            addGlyph(glyph, x, baseline, {.color = color, .param = width}, gpu::kUiSdf);
        }
    }
}

Result<void> QuadBatcher::createPages() {
    while (glyphs_ != nullptr && pages_.size() < glyphs_->pageCount()) {
        auto texture = device_->createTexture(
            rhi::TextureDesc{.width = glyphs_->desc().pageSize,
                             .height = glyphs_->desc().pageSize,
                             .format = rhi::Format::Rgba8Unorm,
                             .usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::TransferDst,
                             .debugName = "ui_glyph_page"});
        if (!texture) {
            return std::unexpected(texture.error());
        }
        pages_.push_back({.texture = *texture});
    }
    return {};
}

std::vector<rg::TextureId> QuadBatcher::uploadGlyphs(rg::RenderGraph& graph, rg::BufferId buffer,
                                                     std::uint64_t offset) {
    std::vector<rg::TextureId> targets(pages_.size());
    copies_.clear();
    for (const AtlasUpload& upload : glyphs_->uploads()) {
        rg::TextureId& target = targets[upload.page];
        if (!target.isValid()) {
            const Page& page = pages_[upload.page];
            target = graph.importTexture(
                page.texture,
                {.state = page.written ? kPageRead : rg::ResourceState{}, .name = "ui_glyph_page"});
        }
        copies_.push_back(
            {.offset = offset, .page = upload.page, .target = target, .rect = upload.rect});
        offset += upload.rgba.size();
    }
    auto pass = graph.addPass(
        "ui_glyph_upload", rhi::QueueType::Graphics, [this, buffer](rg::PassContext& c) {
            for (const Copy& copy : copies_) {
                c.commands().copyBufferToTextureRegion(
                    c.buffer(buffer), copy.offset, c.texture(copy.target), 0, copy.rect.x,
                    copy.rect.y, copy.rect.width, copy.rect.height);
                pages_[copy.page].written = true;
            }
            // Only now: a frame that fails before this pass records declares the uploads again.
            glyphs_->clearUploads();
        });
    pass.read(buffer, rg::Access::TransferSrc);
    std::erase_if(targets, [](rg::TextureId id) { return !id.isValid(); });
    for (rg::TextureId& target : targets) {
        target = pass.write(target, rg::Access::TransferDst);
    }
    return targets;
}

std::optional<rhi::RenderingArea> QuadBatcher::damage(platform::Extent extent) {
    currentDraw_.clear();
    currentDraw_.reserve(quads_.size());
    bool full = !damagePrepared_ || (glyphs_ != nullptr && !glyphs_->uploads().empty());
    for (gpu::UiQuad quad : quads_) {
        const auto clip = clips_[quad.kindClip >> 8U];
        quad.kindClip &= 0xffU;
        // An image may get new texels without changing its draw instruction.
        full |= quad.kindClip == gpu::kUiImage;
        currentDraw_.push_back({quad, clip});
    }
    std::swap(previousDraw_, currentDraw_);
    damagePrepared_ = true;
    if (full) {
        return std::nullopt;
    }

    // Compare the submitted float bits, including signed zero, without comparing object padding.
    const auto sameFloat = [](float a, float b) {
        return std::bit_cast<std::uint32_t>(a) == std::bit_cast<std::uint32_t>(b);
    };
    const auto samePoint = [&](gpu::Float2 a, gpu::Float2 b) {
        return sameFloat(a.x, b.x) && sameFloat(a.y, b.y);
    };
    const auto same = [&](const Draw& a, const Draw& b) {
        return samePoint(a.quad.position, b.quad.position) && samePoint(a.quad.size, b.quad.size) &&
               samePoint(a.quad.uv0, b.quad.uv0) && samePoint(a.quad.uv1, b.quad.uv1) &&
               a.quad.color == b.quad.color && a.quad.texture == b.quad.texture &&
               a.quad.kindClip == b.quad.kindClip && sameFloat(a.quad.param, b.quad.param) &&
               samePoint(a.clip.min, b.clip.min) && samePoint(a.clip.max, b.clip.max);
    };
    const auto [oldStart, newStart] = std::ranges::mismatch(currentDraw_, previousDraw_, same);
    const auto oldBack = std::ranges::subrange(oldStart, currentDraw_.end()) | std::views::reverse;
    const auto newBack = std::ranges::subrange(newStart, previousDraw_.end()) | std::views::reverse;
    const auto [oldEnd, newEnd] = std::ranges::mismatch(oldBack, newBack, same);

    auto left = static_cast<float>(extent.width);
    auto top = static_cast<float>(extent.height);
    float right = 0.0F;
    float bottom = 0.0F;
    const auto include = [&](const Draw& draw) {
        const auto& q = draw.quad;
        const auto& c = draw.clip;
        left = std::min(left, std::max(q.position.x, c.min.x));
        top = std::min(top, std::max(q.position.y, c.min.y));
        right = std::max(right, std::min(q.position.x + q.size.x, c.max.x));
        bottom = std::max(bottom, std::min(q.position.y + q.size.y, c.max.y));
    };
    // Keep equal draws between changed draws out of the box without matching across draw order.
    auto oldDraw = oldStart;
    auto newDraw = newStart;
    for (; oldDraw != oldEnd.base() && newDraw != newEnd.base(); ++oldDraw, ++newDraw) {
        if (!same(*oldDraw, *newDraw)) {
            include(*oldDraw);
            include(*newDraw);
        }
    }
    std::ranges::for_each(std::ranges::subrange(oldDraw, oldEnd.base()), include);
    std::ranges::for_each(std::ranges::subrange(newDraw, newEnd.base()), include);

    const auto pixel = [](float value, std::uint32_t limit) {
        return static_cast<std::uint32_t>(std::clamp(value, 0.0F, static_cast<float>(limit)));
    };
    const auto x0 = pixel(std::floor(left), extent.width);
    const auto y0 = pixel(std::floor(top), extent.height);
    const auto x1 = pixel(std::ceil(right), extent.width);
    const auto y1 = pixel(std::ceil(bottom), extent.height);
    if (x1 <= x0 || y1 <= y0) {
        return rhi::RenderingArea{};
    }
    return rhi::RenderingArea{x0, y0, x1 - x0, y1 - y0};
}

void QuadBatcher::forgetDamage() noexcept {
    damagePrepared_ = false;
    previousDraw_.clear();
}

Result<rg::TextureId> QuadBatcher::record(rg::RenderGraph& graph, rg::TextureId target,
                                          platform::Extent extent, const Placement& placement) {
    if (quads_.empty()) {
        return target;
    }
    std::span<const AtlasUpload> uploads;
    if (glyphs_ != nullptr) {
        uploads = glyphs_->uploads();
    }
    std::vector<gpu::UiClip> placed = clips_;
    for (gpu::UiClip& clip : placed) {
        clip.min = {clip.min.x + placement.x, clip.min.y + placement.y};
        clip.max = {clip.max.x + placement.x, clip.max.y + placement.y};
        if (placement.clip) {
            const auto width = static_cast<float>(placement.clip->width);
            const auto height = static_cast<float>(placement.clip->height);
            clip.min = {std::max(clip.min.x, placement.x), std::max(clip.min.y, placement.y)};
            clip.max = {std::min(clip.max.x, placement.x + width),
                        std::min(clip.max.y, placement.y + height)};
        }
    }
    const auto clips = std::as_bytes(std::span(placed));
    const std::uint64_t quadBytes = quads_.size() * sizeof(gpu::UiQuad);
    std::uint64_t size = clips.size() + quadBytes;
    for (const AtlasUpload& upload : uploads) {
        size += upload.rgba.size();
    }
    const auto reserved = uploads_.reserve(size);
    if (!reserved) {
        return std::unexpected(reserved.error());
    }
    if (const auto created = createPages(); !created) {
        return std::unexpected(created.error());
    }
    const rhi::BufferHandle frameBuffer = *reserved;
    std::span<std::byte> mapped = device_->mappedBytes(frameBuffer);
    const auto append = [&mapped](std::span<const std::byte> bytes) {
        std::ranges::copy(bytes, mapped.begin());
        mapped = mapped.subspan(bytes.size());
    };
    append(clips);
    for (gpu::UiQuad quad : quads_) {
        const std::uint32_t kind = quad.kindClip & 0xFFU;
        if (kind == gpu::kUiMsdf || kind == gpu::kUiSdf) {
            quad.texture = device_->sampledIndex(pages_[quad.texture].texture);
        } else if (kind == gpu::kUiLine) {
            quad.uv0 = {quad.uv0.x + placement.x, quad.uv0.y + placement.y};
            quad.uv1 = {quad.uv1.x + placement.x, quad.uv1.y + placement.y};
        }
        quad.position = {quad.position.x + placement.x, quad.position.y + placement.y};
        append(std::as_bytes(std::span(&quad, 1)));
    }
    for (const AtlasUpload& upload : uploads) {
        append(std::as_bytes(std::span(upload.rgba)));
    }

    const std::uint64_t address = device_->bufferAddress(frameBuffer);
    const gpu::UiParams params{.quads = address + clips.size(),
                               .clips = address,
                               .extent = {extent.width, extent.height},
                               .quadCount = static_cast<std::uint32_t>(quads_.size()),
                               .sampler = device_->samplerIndex(sampler_)};
    const rg::BufferId buffer = graph.importBuffer(frameBuffer, rg::ImportDesc{.name = "ui_quads"});
    std::vector<rg::TextureId> uploaded = images_.upload(graph);
    if (!uploads.empty()) {
        const auto pages = uploadGlyphs(graph, buffer, clips.size() + quadBytes);
        uploaded.insert(uploaded.end(), pages.begin(), pages.end());
    }
    recordedArea_ = placement.area;
    auto pass = graph.addPass(
        "ui_quads", rhi::QueueType::Graphics,
        [this, params, target, over = placement.over](rg::PassContext& c) {
            const std::array colors{
                rhi::ColorAttachment{.texture = c.texture(target),
                                     .load = over ? rhi::LoadOp::Load : rhi::LoadOp::Clear}};
            c.commands().beginRendering(rhi::RenderingDesc{.colors = colors,
                                                           .width = params.extent.x,
                                                           .height = params.extent.y,
                                                           .area = recordedArea_});
            c.commands().bindPipeline(pipeline_);
            c.commands().pushConstants(params);
            c.commands().drawMeshTasks(
                (params.quadCount + gpu::kUiQuadsPerGroup - 1) / gpu::kUiQuadsPerGroup, 1, 1);
            c.commands().endRendering();
        });
    pass.read(buffer, rg::Access::StorageRead, rg::ShaderStages::Mesh | rg::ShaderStages::Fragment);
    for (const rg::TextureId texture : uploaded) {
        pass.read(texture, rg::Access::SampledRead, rg::ShaderStages::Fragment);
        graph.exportTexture(texture, kPageRead);
    }
    return pass.write(target, rg::Access::ColorAttachmentWrite);
}

} // namespace kagami::render_2d
