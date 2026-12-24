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

The optical gallery (docs/rendering.md §15) adds six more models from the same commit, fetched
the same way and never committed:

| Model | License | Attribution |
| --- | --- | --- |
| GlassVaseFlowers | CC0-1.0 | Eric Chadwick, Rico Cilliers |
| DiffuseTransmissionTeacup | CC0-1.0 | Polyhaven.com, Eric Chadwick |
| DiffuseTransmissionPlant | CC-BY-4.0 (model), CC0-1.0 (textures) | Eric Chadwick (CC-BY-4.0); Rico Cilliers (CC0-1.0) |
| AnisotropyBarnLamp | CC-BY-4.0 | Eric Chadwick |
| IridescenceLamp | CC-BY-4.0 | Eric Chadwick |
| Fox | CC0-1.0 (model), CC-BY-4.0 (rig, animation, glTF conversion) | PixelMannen (CC0-1.0); tomkranis (rig and animation); @AsoboStudio and @scurest (conversion) |

Licenses as recorded in each model's `metadata.json` in KhronosGroup/glTF-Sample-Assets.

## Audio

| Path | Source | License |
| --- | --- | --- |
| `audio/fabian.khrtf` | FABIAN head-related transfer function database, F. Brinkmann et al., Audio Communication Group, TU Berlin, [DOI 10.14279/depositonce-5718.4](https://doi.org/10.14279/depositonce-5718.4). Changed: reduced to 25 × 72 directions, diffuse-field equalized, resampled to 48 kHz (docs/audio.md §2) | CC-BY-4.0 |
| `acoustics/plucks.wav` and the scene around it | Authored for Kagami: synthesized notes, an 8 s loop | CC0-1.0 |

## Gray-box diorama

| Path | Source | License |
| --- | --- | --- |
| `diorama/*.luau`, `diorama/*.json` | Authored for Kagami: scripts, levels, sequences, UI, recorded input | Apache-2.0 |
| `diorama/hero.glb`, `diorama/bell.glb` | Authored for Kagami: generated meshes and clips, no outside source | CC0-1.0 |
| `diorama/*.wav`, `diorama/*.png` | Authored for Kagami: synthesized sounds and two music loops, drawn UI images | CC0-1.0 |

Its fonts are those below, found through `kagami_cook --search-path`.

## Fonts

Bundled fonts for text shaping and the MSDF glyph atlas (Charter §14.3, Phase 8). The Noto fonts
carry no Reserved Font Names. The SIL Open Font License 1.1 text is in `fonts/OFL.txt`.

| Path | Source | License |
| --- | --- | --- |
| `fonts/NotoSans-Regular.ttf` | notofonts/notofonts.github.io `fonts/NotoSans/hinted/ttf/` at `6970362` | OFL-1.1 |
| `fonts/NotoSansArabic-Regular.ttf` | same repository and commit, `fonts/NotoSansArabic/hinted/ttf/` | OFL-1.1 |
| `fonts/NotoSansHebrew-Regular.ttf` | same repository and commit, `fonts/NotoSansHebrew/hinted/ttf/` | OFL-1.1 |
| `fonts/NotoSansSC-Regular.otf` | notofonts/noto-cjk release `Sans2.004`, `Sans/SubsetOTF/SC/NotoSansSC-Regular.otf`, subset (below) | OFL-1.1 |

`NotoSansSC-Regular.otf` is subset with fontTools `pyftsubset --layout-features='*'` to printable
ASCII plus GB2312 rows 1–9 (punctuation, kana, Greek, Cyrillic) and level 1 (3755 hanzi): 4532
characters, 1.17 MB instead of 8.3 MB, below the in-tree binary limit.

## Retained UI samples

| Path | Source | License |
| --- | --- | --- |
| `ui/training.ui.json` | Authored for Kagami (retained UI document) | CC0-1.0 |
