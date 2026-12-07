// SPDX-License-Identifier: Apache-2.0
#pragma once

// CPU profiling zones (Charter §22). With KAGAMI_ENABLE_TRACY they become Tracy zones; otherwise
// they compile to nothing. GPU zones are reported by the render graph from pass timestamps.

// NOLINTBEGIN(cppcoreguidelines-macro-usage): zones need the enclosing scope and source location.
#ifdef KAGAMI_ENABLE_TRACY
#include <tracy/Tracy.hpp>

/// Profiles the enclosing scope under a string-literal name.
#define KAGAMI_PROFILE_ZONE(name) ZoneScopedN(name)
/// Marks the end of a frame on the profiler's frame timeline.
#define KAGAMI_PROFILE_FRAME() FrameMark
#else
#define KAGAMI_PROFILE_ZONE(name) static_cast<void>(0)
#define KAGAMI_PROFILE_FRAME() static_cast<void>(0)
#endif
// NOLINTEND(cppcoreguidelines-macro-usage)
