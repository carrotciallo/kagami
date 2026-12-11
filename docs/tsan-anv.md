# ThreadSanitizer reports inside Mesa Vulkan drivers (ANV, RADV)

Tracking note for the `race:libvulkan_intel.so` and `race:libvulkan_radeon.so` suppressions in
[tests/support/tsan_suppressions.txt](../tests/support/tsan_suppressions.txt). It records what was
observed, what was and was not concluded, and what would be needed to narrow the exemption.

## Observed

`rhi.gpu.sync` fails under TSan when pipelines are created concurrently from job workers on Intel
Arc B390 with Mesa ANV. Both conflicting stacks enter `libvulkan_intel.so` from `runPipelineJob`
([engine/rhi/src/pipelines.cpp](../engine/rhi/src/pipelines.cpp)); no frame in the report belongs to
engine code. Three fresh targeted processes reproduced it, exit code 66 each.

| Field | Value |
| --- | --- |
| Driver | Mesa ANV 26.2.8 (device `apiVersion` 1.4.354) |
| Loader / layer | Vulkan 1.4.363 |
| Host | Core Ultra X7 358H, Fedora 44, Clang 22.1.8 |
| Report | `mmap64` vs. `memcpy`, both inside `libvulkan_intel.so` |
| Also | validation layer reports nothing for the same run, in both Sync and GPU-AV modes |

Source: issue #2 and the verification report in PR #5.

## Instrumented-driver findings (2026-12-10)

The [RADV report](https://github.com/carrotciallo/kagami/issues/18#issuecomment-7584550267)
and [ANV report](https://github.com/carrotciallo/kagami/issues/28#issuecomment-7588884932)
ran all five GPU binaries with TSan-instrumented Mesa and the corresponding whole-library
suppression removed. These are reported verification results, not new runs made for this note.

| Driver | RHI / render graph reports | Renderer / runtime / MCP reports | Cases |
| --- | --- | --- | --- |
| RADV 26.3.1, RX 7900 XT | 0 / 0 | 2 / 3 / 4 | 11/11, 5/5, 25/25, 5/5, 7/7 |
| ANV 26.2.8, Arc B390 | 0 / 0 | 2 / 2 / 2 | 11/11, 5/5, 24/25, 5/5, 7/7 |

Both drivers' remaining reports access Mesa globals in `spirv_to_nir.c`: initialization of
`mesa_spirv_debug` through glibc C11 `call_once` (a TSan interceptor gap, supported by an ANV
standalone `call_once`/`pthread_once` comparison), and the debug-only unsynchronized lazy init of
`vtn_log.default_level`. Engine frames appear only as callers; none accesses the raced globals.
System-driver renderer reports dropped from 39 to 2 on RADV and 619 to 2 on ANV after instrumentation.
All six ANV runs had zero Sync validation messages. The older ANV TSan renderer baseline failed
D-c's mirror trail check (16 px versus 15); the later #29 dev/ASan baseline passed (13 px).
That quality discrepancy is separate from race classification and is not evidence of a race fix.

The ANV instrumented build needed an external Mesa futex-declaration guard patch and retained
Mesa's compile-time TSan ignorelist; the linked report records both. These sweeps classify the
exercised paths, not every possible driver or engine-adjacent race.

## Why the engine does not work around it

`vkCreatePipelineCache` is called without `VK_PIPELINE_CACHE_CREATE_EXTERNALLY_SYNCHRONIZED_BIT`
([engine/rhi/src/pipelines.cpp](../engine/rhi/src/pipelines.cpp)), so per the specification the
cache's internal synchronization is the driver's responsibility:
<https://docs.vulkan.org/refpages/latest/refpages/source/vkCreatePipelineCache.html>.

Two workarounds were considered and rejected for now:

1. **Set the externally-synchronized bit.** It tells the driver the caller serialises access itself.
   With concurrent creation still allowed by the engine, that would be a false promise about our own
   behaviour, and it changes driver code paths while the cause is unknown.
2. **Serialize `vkCreate*Pipelines` behind a mutex.** This removes the concurrency rather than the
   report, and it would also remove the startup win that issue #4 ("asynchronous pipeline creation
   on the job system") exists to obtain. Adopting it needs evidence that concurrent creation is
   unsafe on this driver, which is exactly what is missing.

## Current exemption scope

`race:libvulkan_intel.so` suppresses **every** race TSan reports with a frame in that module, not
only the `mmap64`/`memcpy` stack above. The engine-level guarantee is weaker than it looks: TSan is
still clean for loader and validation-layer frames and for all engine frames, but on ANV (and on
RADV, below) a real engine-adjacent race reported inside the driver would also be hidden.

`deadlock:libVkLayer_khronos_validation.so` is a separate, narrower entry (a loader/validation
lock-order inversion on one thread) and is unaffected by this note.

## RADV: same pattern

RADV passed only while concurrent creation was limited to one RHI test with two workers. Once the
renderer queued all of its start-up pipelines on the job system (issue #4), the renderer GPU suite
(now `renderer.gpu.{smoke,quality}.{sync,gpuav}`), `apps.render_demo.*` and `assets.mirror0.cook`
failed under TSan without `race:libvulkan_radeon.so`, so the suppression file now carries that entry too.

| Field | Value |
| --- | --- |
| Driver | Mesa RADV 26.3.1 (Arch `vulkan-radeon 3:26.3.1-5`), RX 7900 XT |
| Host | CachyOS, Clang 23.1.5 |
| Report | `strcmp`, `memcpy`, `memset`, `__vsnprintf_chk` on 2096-byte heap blocks the driver allocated on other workers; ~160 reports per Sync run of the renderer suite before the smoke/quality split |
| Engine frames | only `runPipelineJob` calling `vkCreate*Pipelines`; none on the conflicting memory |

Two checks place it inside the driver's compile path rather than in a cache the engine controls: the
report count is unchanged with `MESA_SHADER_CACHE_DISABLE=true` (164 → 156) and with
`VK_NULL_HANDLE` passed instead of the engine's `VkPipelineCache` (171). The instrumented-driver results above now distinguish the missing synchronization visibility
from the two Mesa-global reports on the exercised paths. The same engine workarounds remain
unjustified.

## Disposition and limits

Keep both whole-library entries for prebuilt-driver runs. Narrow source-frame patterns cannot
restore synchronization that an uninstrumented driver does not expose, and would bring back
hundreds of unclassified reports. No engine serialization or pipeline-cache flag change is justified.
The remaining debug Mesa race can be reported upstream independently; its fix alone would not
remove the prebuilt-driver instrumentation gap.

Revisit this policy when the TSan verification flow uses instrumented drivers, a runtime or driver
change demonstrably restores synchronization visibility, or a reproducible engine-owned conflicting
access appears. Whole-library suppression can hide an engine-adjacent race whose stack passes
through a driver, so a clean suppressed run is not proof that none exists.
