// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "tsnc_codec.hpp"

namespace kagami::tsnc {

struct TsncCodec::Impl {
    rhi::Device* device = nullptr;
    rhi::PipelineHandle trainStep;
    rhi::PipelineHandle adamWeights;
    rhi::PipelineHandle adamLatents;
    rhi::PipelineHandle bc1Project;
    rhi::PipelineHandle decodeFma;
    rhi::PipelineHandle decodeWmma;
    rhi::SamplerHandle repeatSampler;

    Impl() = default;
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;
    Impl(Impl&&) = delete;
    Impl& operator=(Impl&&) = delete;

    ~Impl() {
        if (device == nullptr) {
            return;
        }
        for (const rhi::PipelineHandle p :
             {trainStep, adamWeights, adamLatents, bc1Project, decodeFma, decodeWmma}) {
            if (p.isValid()) {
                device->destroyPipeline(p);
            }
        }
        if (repeatSampler.isValid()) {
            device->destroySampler(repeatSampler);
        }
    }
};

} // namespace kagami::tsnc
