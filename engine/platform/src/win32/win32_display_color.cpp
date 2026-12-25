// SPDX-License-Identifier: Apache-2.0
// The luminance range and primaries of a monitor through IDXGIOutput6 (docs/rendering.md §10.2).
#include "win32_display_color.hpp"

#include <wrl/client.h>

namespace kagami::platform::detail {

using Microsoft::WRL::ComPtr;

DisplayColorInfo toDisplayColor(const DXGI_OUTPUT_DESC1& output) {
    DisplayColorInfo color;
    // In SDR mode Windows maps to SDR white, so the panel's own peak says nothing.
    if (output.ColorSpace != DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
        !(output.MaxLuminance > 0.0F)) {
        return color;
    }
    color.source = DisplayColorSource::Dxgi;
    color.peakNits = static_cast<double>(output.MaxLuminance);
    color.minNits = static_cast<double>(output.MinLuminance);
    const auto point = [](const FLOAT(&xy)[2]) {
        return color::Chromaticity{static_cast<double>(xy[0]), static_cast<double>(xy[1])};
    };
    const color::RgbColorSpace primaries{.red = point(output.RedPrimary),
                                         .green = point(output.GreenPrimary),
                                         .blue = point(output.BluePrimary),
                                         .white = point(output.WhitePoint)};
    // A display without an EDID entry for them reports zeros.
    const auto known = [](const color::Chromaticity& c) { return c.x > 0.0 && c.y > 0.0; };
    if (known(primaries.red) && known(primaries.green) && known(primaries.blue) &&
        known(primaries.white)) {
        color.primaries = primaries;
    }
    return color;
}

DisplayColorInfo queryDisplayColor(HMONITOR monitor) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        return {};
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, &adapter)); ++a) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, &output)); ++o) {
            ComPtr<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 desc{};
            if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc)) &&
                desc.Monitor == monitor) {
                return toDisplayColor(desc);
            }
        }
    }
    return {};
}

} // namespace kagami::platform::detail
