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

## Not concluded

**This is not recorded as a confirmed driver bug, and not as an engine bug.** The report is
consistent with a driver whose internal hand-off uses atomics the TSan runtime cannot instrument in
a prebuilt shared object, but that has not been demonstrated — a genuine data race in the driver
would look identical from outside it. No cause is asserted until one of the paths below resolves it.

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
`VK_NULL_HANDLE` passed instead of the engine's `VkPipelineCache` (171). As with ANV, nothing here
shows whether this is uninstrumented synchronization or a real driver race, and the same
workarounds were rejected for the same reasons. Narrowing both entries is tracked in issue #18.

## What would narrow or remove it

- A TSan-instrumented ANV build, to show whether the hand-off is atomic and uninstrumented or a real
  race. This is the direct route and needs no engine change.
- An upstream driver fix or report that states the guarantee explicitly; then the entry can be
  dropped and the suite re-run.
- Failing both, a reproducible engine-side trigger that shows the report depends on our call pattern
  rather than on the driver alone.

Until one of these lands, the entry stays and this note is the record of its extent.
