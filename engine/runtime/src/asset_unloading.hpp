// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <kagami/renderer/renderer.hpp>
#include <kagami/runtime/assets.hpp>

namespace kagami::runtime {

void removeMaterials(renderer::Renderer& renderer, const Asset& asset);

} // namespace kagami::runtime
