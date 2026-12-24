// SPDX-License-Identifier: Apache-2.0
#pragma once

// Models: glTF files and procedural meshes, with their meshes, textures, animation and collider.

#include "output.hpp"

namespace kagami::cooker {

[[nodiscard]] Result<void> cookGltf(Output& out, const Source& source);
[[nodiscard]] Result<void> cookProcMesh(Output& out, const Source& source);

} // namespace kagami::cooker
