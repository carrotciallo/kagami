# Kagami Engine — Claude Code Guide

@AGENTS.md

All mandatory architecture, layering, C++23/Slang, verification, and Git rules live in `AGENTS.md` (with `ARCHITECTURE_CHARTER.md` authoritative on any conflict). Do not duplicate or diverge from them here; use this file as a fast operational reference.

---

## Quick Commands

Use `gh` by default for GitHub work (see AGENTS.md §5). For example, `gh pr checks <number>` shows CI status.

```bash
# Build (always out-of-source under build/<preset>)
cmake --build build/dev --target <target> -j8

# Regenerate committed schema outputs after editing any schema/*.json
cmake --build build/dev --target kagami_schema

# Fast CPU policy & schema gates (no GPU required)
ctest --test-dir build/dev -R '^(repo\.|schema\.)' --output-on-failure

# Formatting check (CI pins clang-format 23.1.4)
git ls-files '*.hpp' '*.cpp' '*.h' '*.c' | xargs clang-format --dry-run --Werror

# Targeted GPU test, once on the final diff (tiers: AGENTS.md §4.3)
VK_LOADER_LAYERS_DISABLE=~implicit~ \
VK_LOADER_DISABLE_DYNAMIC_LIBRARY_UNLOADING=1 \
MESA_SHADER_CACHE_DIR=build/dev/mesa-shader-cache \
KAGAMI_TEST_VALIDATION=sync \
  build/dev/tests/<gpu_test_binary> -tc="*<pattern>*"

# High-risk tier only (rhi, render_graph, GPU synchronization): repeat with KAGAMI_TEST_VALIDATION=gpuav
# Every pass that runs must report 0 validation messages

# Sanitizer runs (CPU/sim changes -> asan; jobs/audio/streaming/multi-queue -> tsan)
cmake --build build/asan --target <test_target> -j8 && ctest --test-dir build/asan -R "<regex>" --output-on-failure

# Standalone shipping packages (verify when touching export, stripping, notices, or asset lookup)
cmake --preset ship && cmake --build --preset ship
```

---

## Subsystem Doc Routing

Read the relevant LLD before non-trivial edits. **Context tip**: `docs/rendering.md` (~185 KB) is large—grep headings first and read only the needed section. Check `tests/cmake/{policy,cpu,gpu}.cmake` to locate exact CTest names and binaries.

| Area / Directory | Read First |
| :--- | :--- |
| Lighting, GI, neural reconstruction, HDR, toon (`engine/renderer`, `shaders/`) | `docs/rendering.md`, `docs/rfc/0003-stylized-lighting.md` |
| Orthographic camera & depth (`CameraDesc`, `common/geometry.slang`) | `docs/orthographic.md` |
| Culling, Hi-Z, cluster LOD, TLAS residency, streaming (`engine/renderer`, `tools/cooker`) | `docs/geometry.md` |
| Render Graph & barriers (`engine/render_graph`) | `docs/render_graph.md` |
| Schema generator, ECS, cooker, replay, Luau (`engine/runtime`, `tools/schemac`, `tools/cooker`) | `docs/data_model.md` |
| Tier 1 Physics (`engine/physics`, `engine/runtime/src/physics_sync.cpp`) | `docs/physics.md` |
| Animation & GPU skinning (`engine/animation`, `shaders/skin.slang`) | `docs/animation.md` |
| Audio & RT acoustics (`engine/audio`, `shaders/acoustics*.slang`) | `docs/audio.md` |
| Text, MSDF, IME, retained UI, debug overlay (`engine/render_2d`, `engine/platform`) | `docs/ui.md` |
| Action input & gamepads (`engine/platform`, `engine/runtime`) | `docs/input.md` |
| Prefabs, levels, anim graphs, IK, cameras, sequences, navmesh (`engine/runtime`, `engine/navigation`, `apps/diorama`) | `docs/gameplay.md` |
| MCP server, tools, layout, perception (`engine/agent_mcp`) | `docs/mcp.md` |
| Shipping export, saves, settings, notices, release stripping (`tools/export`, `cmake/KagamiGame.cmake`) | `docs/shipping.md` |
| Benchmark and its metrics (`apps/bench/`, `kagami_bench`) | `docs/bench.md` |
| Editor (`apps/editor/`, `kagami_editor`) | `AGENTS.md` §1, `docs/editor.md` (user guide), `docs/rfc/0006-editor.md` §§3–6, `docs/ui.md` §6.7, `docs/mcp.md` §1.1, `docs/roadmap.md` Phase 12 |

---

## Top Footguns

- **Never hand-edit generated schema files** (`shader_lib/{aces,scene,passes,ui}.{hpp,slang}`, `runtime/{components,cooked}.hpp`). Edit `schema/*.json` and run `kagami_schema`; `schema.drift` enforces exact match.
- **No transitive module includes**: `engine/CMakeLists.txt` `DEPS` is a direct-dependency allow-list enforced by `repo.layering`. Never include `<vulkan/vulkan.h>`, `volk`, `VMA`, or vendor SDK headers outside `engine/rhi/src/`.
- **Keep GPU runs safe**: Never add live GPU-hang tests to CTest, and do not run GPU suites while another heavy GPU compute workload is active on the host.
- **License & notice parity**: Adding/bumping a dependency in `cmake/KagamiDependencies.cmake` requires updating `cmake/KagamiNotices.json` (`repo.notices`); adding assets requires updating `assets/licenses.json` (`repo.asset_licenses`).
- **Stage explicitly**: Never run `git add .` or `git add -A`; inspect `git status` and `git diff --cached` before committing.
