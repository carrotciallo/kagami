# SPDX-License-Identifier: Apache-2.0
# Engine module registry: the single source of truth for module layers and dependencies
# (Charter §5). Declare bottom-up; kagami_add_module() rejects upward and disallowed
# same-layer edges, and the layering test checks #include directives against this graph.

# Layer 0
kagami_add_module(NAME core LAYER 0 DETERMINISTIC_FP)
kagami_add_module(NAME platform LAYER 0 DEPS core)
kagami_add_module(NAME shader_lib LAYER 0)

# Layer 1
kagami_add_module(NAME rhi LAYER 1 DEPS core platform shader_lib)
kagami_add_module(NAME physics LAYER 1 DEPS core DETERMINISTIC_FP)
kagami_add_module(NAME animation LAYER 1 DEPS core DETERMINISTIC_FP)
kagami_add_module(NAME audio LAYER 1 DEPS core platform)

# Layer 2
kagami_add_module(NAME render_graph LAYER 2 DEPS rhi)

# Layer 3
kagami_add_module(NAME renderer LAYER 3 DEPS render_graph shader_lib)
kagami_add_module(NAME render_2d LAYER 3 DEPS render_graph shader_lib)

# Layer 4
kagami_add_module(NAME runtime LAYER 4
    DEPS renderer render_2d physics animation audio
    DETERMINISTIC_FP)

# Layer 5
kagami_add_module(NAME agent_mcp LAYER 5 DEPS runtime renderer)
