# SPDX-License-Identifier: Apache-2.0
# Patch step of Recast (KagamiDependencies.cmake), run in its source directory. Tiles must not depend
# on the machine that builds them.

include("${CMAKE_CURRENT_LIST_DIR}/KagamiPatch.cmake")

# C libraries order equal elements differently in qsort.
kagami_patch(Recast/Source/RecastContour.cpp
    "#include <stdlib.h>\n"
    "#include <stdlib.h>\n#include <algorithm>\n")
kagami_patch(Recast/Source/RecastContour.cpp
    "qsort(region.holes, region.nholes, sizeof(rcContourHole), compareHoles)"
    "std::stable_sort(region.holes, region.holes + region.nholes, [](const rcContourHole& a, const rcContourHole& b) { return compareHoles(&a, &b) < 0; })")
kagami_patch(Recast/Source/RecastContour.cpp
    "qsort(diags, ndiags, sizeof(rcPotentialDiagonal), compareDiagDist)"
    "std::stable_sort(&diags[0], &diags[0] + ndiags, [](const rcPotentialDiagonal& a, const rcPotentialDiagonal& b) { return compareDiagDist(&a, &b) < 0; })")
# Meant is the diagonal that is tested. The one of the hole may lie behind the last one, where
# nothing was written.
kagami_patch(Recast/Source/RecastContour.cpp
    "intersectSegContour(pt, corner, diags[i].vert,"
    "intersectSegContour(pt, corner, diags[j].vert,")
# The parts of a tile start at multiples of 4 bytes, but links hold 64-bit references.
kagami_patch(Detour/Include/DetourCommon.h
    "inline int dtAlign4(int x) { return (x+3) & ~3; }"
    "inline int dtAlign4(int x) { return (x+7) & ~7; }")
