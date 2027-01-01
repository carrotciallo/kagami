# Asset sources and licenses

Generated from `licenses.json` by `cmake -DKAGAMI_ROOT=. -DWRITE=ON -P cmake/KagamiAssetLicenses.cmake`.

Source-format sample content (AGENTS.md §3.1). Cooked output goes to `build/`. The files of
`kagami_sample_models/` are too large to commit: `cmake/KagamiDependencies.cmake` fetches them by
SHA-256 into `build/<preset>/_deps/`, and `kagami_cook --search-path` finds them there. Those of
`kagami_bistro/` are only for `kagami_bench`: its `kagami_bench_bistro` target fetches them
into `build/<preset>/bench/` (`docs/bench.md` §1).

| Asset | Files | Author | Source | License | Changes |
| --- | --- | --- | --- | --- | --- |
| Mirror-0 room | `mirror0/*` | Kagami contributors | Authored for Kagami | [Apache-2.0](https://www.apache.org/licenses/LICENSE-2.0) |  |
| Acoustics scene | `acoustics/*` | Kagami contributors | Authored for Kagami: a room and synthesized notes | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| Diorama levels, scripts and UI | `diorama/*.json`<br>`diorama/*.luau` | Kagami contributors | Authored for Kagami | [Apache-2.0](https://www.apache.org/licenses/LICENSE-2.0) |  |
| Diorama models, sounds and images | `diorama/*.glb`<br>`diorama/*.wav`<br>`diorama/*.png` | Kagami contributors | Authored for Kagami: generated meshes and clips, synthesized sounds and music, drawn images | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| UI samples | `ui/*` | Kagami contributors | Authored for Kagami | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| FABIAN head-related transfer functions | `audio/fabian.khrtf` | F. Brinkmann et al., Audio Communication Group, TU Berlin | https://doi.org/10.14279/depositonce-5718.4 | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) | Reduced to 25 x 72 directions, diffuse-field equalized, resampled to 48 kHz (docs/audio.md, section 2) |
| Noto Sans | `fonts/NotoSans-Regular.ttf` | The Noto Project Authors | https://github.com/notofonts/notofonts.github.io (6970362) | [OFL-1.1](https://openfontlicense.org) |  |
| Noto Sans Arabic | `fonts/NotoSansArabic-Regular.ttf` | The Noto Project Authors | https://github.com/notofonts/notofonts.github.io (6970362) | [OFL-1.1](https://openfontlicense.org) |  |
| Noto Sans Hebrew | `fonts/NotoSansHebrew-Regular.ttf` | The Noto Project Authors | https://github.com/notofonts/notofonts.github.io (6970362) | [OFL-1.1](https://openfontlicense.org) |  |
| Noto Sans Mono | `fonts/NotoSansMono-Regular.ttf` | The Noto Project Authors | https://github.com/notofonts/notofonts.github.io (6970362) | [OFL-1.1](https://openfontlicense.org) | Subset with fontTools pyftsubset --layout-features='*' to Latin-1, common punctuation, arrows and signs of comparison |
| Noto Sans SC | `fonts/NotoSansSC-Regular.otf` | Adobe | https://github.com/notofonts/noto-cjk (Sans2.004, SubsetOTF/SC) | [OFL-1.1](https://openfontlicense.org) | Subset with fontTools pyftsubset --layout-features='*' to printable ASCII, rows 1-9 and level 1 of GB2312: 4532 characters |
| BoomBox | `kagami_sample_models/BoomBox.glb` | Microsoft | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| Lantern | `kagami_sample_models/Lantern.glb` | sbtron (Microsoft), Frank Galligan | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| WaterBottle | `kagami_sample_models/WaterBottle.glb` | Microsoft | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| Avocado | `kagami_sample_models/Avocado.glb` | Microsoft | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| GlassVaseFlowers | `kagami_sample_models/GlassVaseFlowers.glb` | Eric Chadwick, Rico Cilliers | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| DiffuseTransmissionTeacup | `kagami_sample_models/DiffuseTransmissionTeacup.glb` | Polyhaven.com, Eric Chadwick | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0/) |  |
| DiffuseTransmissionPlant | `kagami_sample_models/DiffuseTransmissionPlant.glb` | Eric Chadwick (model, CC-BY-4.0), Rico Cilliers (textures, CC0-1.0) | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) |  |
| AnisotropyBarnLamp | `kagami_sample_models/AnisotropyBarnLamp.glb` | Eric Chadwick | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) |  |
| IridescenceLamp | `kagami_sample_models/IridescenceLamp.glb` | Eric Chadwick | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) |  |
| Fox | `kagami_sample_models/Fox.glb` | PixelMannen (model, CC0-1.0), tomkranis (rig and animation), @AsoboStudio and @scurest (conversion) | https://github.com/KhronosGroup/glTF-Sample-Assets (e124e8d) | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) |  |
| Bistro | `kagami_bistro/*` | Amazon Lumberyard | Amazon Lumberyard Bistro, Open Research Content Archive (ORCA), July 2017, http://developer.nvidia.com/orca/amazon-lumberyard-bistro | [CC-BY-4.0](https://creativecommons.org/licenses/by/4.0/) | Converted to glTF; interior and exterior joined; new roughness of materials and strength of lamps; door, fans, lamps and scooter split into models of their own; a mirror, a sun and a moon added |
