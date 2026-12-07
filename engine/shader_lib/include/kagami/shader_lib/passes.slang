// SPDX-License-Identifier: Apache-2.0
// Slang mirror of kagami/shader_lib/passes.hpp: push-constant blocks of the renderer passes.

import "kagami/shader_lib/aces.slang";
import "kagami/shader_lib/scene.slang";

struct VisBufferParams
{
    FrameConstants* frame;
};

struct GBufferSlots
{
    uint position;
    uint normal;
    uint geometric;
    uint albedo;
};

struct ResolveParams
{
    FrameConstants* frame;
    uint visibility;
    GBufferSlots gbuffer;
    uint radiance;
};

struct DirectParams
{
    FrameConstants* frame;
    GBufferSlots gbuffer;
    uint radiance;
    uint padding;
};

struct IndirectParams
{
    FrameConstants* frame;
    GBufferSlots gbuffer;
    uint incident;
    uint padding;
};

static const uint kAccumulateTemporal = 0;
static const uint kAccumulateConverge = 1;

struct AccumulateParams
{
    FrameConstants* frame;
    GBufferSlots gbuffer;
    uint direct;
    uint incident;
    uint motion;
    uint historyIn;
    uint historyOut;
    uint distanceIn;
    uint distanceOut;
    uint mode;
    uint reset;
    uint maxSamples;
};

struct SpatialParams
{
    FrameConstants* frame;
    GBufferSlots gbuffer;
    uint history;
    uint output;
    uint enabled;
    uint padding;
};

static const uint kViewLit = 0;
static const uint kViewInstanceIds = 1;

struct DrtParams
{
    FrameConstants* frame;
    AcesParams* aces;
    uint radiance;
    uint visibility;
    uint hudless;
    uint view;
};

static const uint kEncodingSrgb = 0;
static const uint kEncodingPq = 1;

struct EncodeParams
{
    uint2 extent;
    uint hudless;
    uint target;
    uint encoding;
    uint testPattern;
};

struct PickParams
{
    FrameConstants* frame;
    PickResult* result;
    uint visibility;
    uint position;
    uint2 pixel;
};
