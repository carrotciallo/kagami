# Asset sources and licenses

Source-format sample content (AGENTS.md §3.1). Cooked output goes to `build/`.

| Path | Source | License |
| --- | --- | --- |
| `mirror0/mirror0.scene.json` | Authored for Kagami (Mirror-0 room layout) | Apache-2.0 |
| `mirror0/room.procmesh.json`, `mirror0/plinth.procmesh.json` | Authored for Kagami (procedural mesh recipes) | Apache-2.0 |
| `mirror0/*.meta.json`, `mirror0/models/*.meta.json` | Authored for Kagami (asset GUIDs and import settings) | Apache-2.0 |

The `models/*.meta.json` files name glTF binaries that are not committed (8–11 MB each, above the
in-tree binary limit). They are Khronos glTF-Sample-Assets (BoomBox, Lantern, WaterBottle,
Avocado) at commit `e124e8d`, CC0-1.0, fetched by SHA-256 into `build/<preset>/_deps/` by
`cmake/KagamiDependencies.cmake` and found through `kagami_cook --search-path`.
