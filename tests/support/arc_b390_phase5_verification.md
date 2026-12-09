# Intel Arc B390 — Phase 5a/5b verification

Issue: [#2](https://github.com/carrotciallo/kagami/issues/2). Date: 2026-12-09.
Baseline: `9705c80` on `main`. The engine and test sources were unchanged during this run.

## Environment

| Component | Version / configuration |
| :--- | :--- |
| GPU | Intel Arc B390 (PTL), ANV |
| Driver | Mesa 26.2.8; device Vulkan API 1.4.354 |
| CPU | Intel Core Ultra X7 358H, 16 logical CPUs |
| OS | Fedora 44; Linux 7.3.6-200.fc44.x86_64 |
| Compiler / tools | Clang 22.1.8; clang-tidy and clang-format 23.1.4; CMake 4.3.0; Ninja |
| Vulkan loader | 1.4.363, built from `vulkan-sdk-1.4.363.0` with Wayland WSI enabled |
| Validation | SDK 1.4.363.1 Khronos layer (API 1.4.363), separate Sync and GPU-AV passes |
| Window tests | Weston 15.0.1, private headless compositor; GL renderer for Vulkan presentation |

The loader, validation layer, Weston and missing distro development packages were supplied
through a temporary user-local prefix. Implicit Vulkan layers and Mesa's on-disk shader cache
were disabled; driver/layer libraries stayed loaded through process exit. The committed
headless launcher was used, with Weston module paths and helper paths mapped to that prefix.
No test connected to the active desktop. Missing drag-and-drop cursor theme names were logged
by the private compositor; no engine suppression was added.

## Full preset results

Each preset was configured and fully built, then run with `ctest --preset <preset>` (the preset
excludes opt-in `live` tests). `KAGAMI_REQUIRE_GPU=1` prevented missing GPU support from passing
as a skip. JUnit output and `LastTest.log` were retained outside the source tree.

| Preset | Configure | Build | CTest exit | Passed | Failed | Skipped |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| dev | 0 | 0 | 8 | 49 | 1 | 0 |
| asan (ASan + UBSan) | 0 | 0 | 0 | 49 | 0 | 0 |
| tsan | 0 | 0 | 8 | 48 | 1 | 0 |

The dev failure is `apps.mirror0.perf`, whose A4 gate uses the RX 7900 XT reference budget:

```text
A4 perf: 340 frames at 1920x1080, 1589632 triangles submitted
A4 GPU frame: median 29.427 ms, p95 29.823 ms (budget 8 ms)
  pass accumulate         median 1.879 ms
  pass build_tlas         median 0.484 ms
  pass direct             median 2.304 ms
  pass drt                median 0.602 ms
  pass encode             median 0.194 ms
  pass indirect           median 3.069 ms
  pass resolve            median 1.097 ms
  pass spatial            median 4.104 ms
  pass upload_instances   median 0.003 ms
  pass visbuffer          median 1.407 ms
  memory geometry                 3.5 MiB
  memory textures                 90.0 MiB
  memory acceleration_structures  10.1 MiB
  memory transient_targets        430.5 MiB
  memory staging                  0.1 MiB
A4 memory: 534.1 MiB in categories, 831.8 MiB device-local reported by the driver
A4 budget exceeded
```

The full timing/memory output above was extracted from the original baseline log, not a new
benchmark run. Per-pass medians are not additive into a frame-time estimate.

The threshold was left unchanged. This result does not meet the reference frame-time budget;
it is not a successful performance gate. All dev functional and validation tests passed,
including `platform.wayland`, `rhi.wayland.{sync,gpuav}`, both windowed Mirror-0 tests and both
render-demo tests. Physical display presentation and HDR output were not exercised.

ASan/UBSan completed the full preset in 534.81 seconds with no sanitizer report and zero
Vulkan validation warning/error messages. Its two Mirror-0 window tests passed in 109.00 s
(Sync) and 112.71 s (GPU-AV). An earlier externally terminated ASan invocation was discarded;
the results above come from a complete fresh invocation.

TSan completed the full preset in 531.27 seconds. `rhi.gpu.sync` failed because of the
data-race report below; all other tests passed. Both Vulkan validation modes produced zero
warning/error messages. The Mirror-0 window tests passed in 109.22 s (Sync) and 114.20 s
(GPU-AV). TSan is **not** a clean pass.

The TSan run reported a data race while the asynchronous pipeline-cache test compiled a mesh
pipeline and a compute pipeline concurrently. The conflicting intercepted operations were:

```text
WARNING: ThreadSanitizer: data race
Write:          memcpy -> libvulkan_intel.so+0x6fbda
                -> runPipelineJob (engine/rhi/src/pipelines.cpp:251)
Previous write: mmap64 -> libvulkan_intel.so+0xf741
                -> runPipelineJob (engine/rhi/src/pipelines.cpp:253)
```

The triggering test is `async pipeline creation on the job system, persisted through the
pipeline cache` in `tests/rhi/rhi_resources_gpu_test.cpp`. The pipeline cache is created with
flags 0. The trace reaches Mesa from both build workers; whether this is a driver issue,
uninstrumented synchronization, or an engine defect remains unresolved. The warning is not
classified as a false positive and no suppression or serialization workaround was added.
The existing committed validation-layer lock-order suppression was left unchanged.

Three fresh targeted processes reproduced the same report (3/3, each exit 66), using
`KAGAMI_TEST_VALIDATION=sync build/tsan/tests/kagami_rhi_gpu_tests
--test-case='async pipeline creation*'`. The doctest assertions passed in each process;
TSan's exit code still correctly failed the run.

The cold ASan asset cook also emitted CMP_Core's `Err: requantized_image_err` diagnostic
318,291 times from its BC7 encoder (`cmp_core/shaders/bc7_encode_kernel.cpp:1815`). The cook
and build exited 0; this was not a compiler warning or sanitizer report. It is recorded here
because a successful build alone does not establish the quality of that encoder output.
No codec/dependency changes or diagnostic suppression were made in this verification.

## Queue families and ownership transfers

| Family | Flags | Count | RHI selection |
| ---: | :--- | ---: | :--- |
| 0 | graphics, compute, transfer, sparse binding, protected | 1 | Graphics, index 0 |
| 1 | compute, transfer, sparse binding | 1 | AsyncCompute, index 0 |
| 2 | transfer, protected | 1 | Transfer, index 0 |

`vulkaninfo` exposes a transfer-only family and the default RHI path selects it. The default
render-graph tests printed `transfer queue: family 2 index 0; graphics family 0`, and exercised
uploads, ownership transfers and graphics/compute dependencies with zero validation messages.
No `RADV_PERFTEST` setting was needed. The registered `.transfer_queue` variants also ran;
that RADV-only environment override does not change the ANV queue choice.

## Deterministic replay

The full presets include `runtime.replay.record` and `runtime.replay.determinism`: record
36,000 ticks, then replay the saved session in three fresh processes using four core workers.
Each replay compares every tick against hashes recorded by the same preset's binary.

| Preset | Record / three replays | Digest | Last tick hash |
| :--- | :--- | :--- | :--- |
| dev | pass / pass | `462fd83b38a36ec9` | `73d0abd7d81544a4` |
| asan | pass / pass | `462fd83b38a36ec9` | `73d0abd7d81544a4` |
| tsan | pass / pass | `462fd83b38a36ec9` | `73d0abd7d81544a4` |

Cross-machine or cross-preset hash equality is not required by the determinism contract.

## TLAS rebuild measurements

The existing async-compute benchmark ran on the otherwise idle GPU with validation off,
8 warm-up frames and 32 timed frames per instance count. Its process exited 0. The reported
GPU pass medians were:

| Instances | Full TLAS rebuild median |
| ---: | ---: |
| 1,000 | 0.927135 ms |
| 10,000 | 1.42547 ms |

These are full rebuilds over instances of a prebuilt cube BLAS, not refits. Validation-on
timings printed by the full suites were excluded from this measurement.

## Reproduction

Use the repository's required SDK/layer and system development packages, then run:

```sh
for preset in dev asan tsan; do
    cmake --preset "$preset" &&
    cmake --build --preset "$preset" &&
    KAGAMI_REQUIRE_GPU=1 ctest --preset "$preset"
done
KAGAMI_TEST_VALIDATION=off KAGAMI_REQUIRE_GPU=1 \
    build/dev/tests/kagami_rhi_gpu_tests --test-case='TLAS full rebuild*'
```

Window suites create their own Weston through `tests/support/headless_wayland.sh`. Do not use
the `live` label for this verification. Benchmark numbers apply only to the GPU/driver named
above. RX 7900 XT measurements were not repeated on this host.

## Follow-up on main `ab04bce`

After the maintainer added the ANV-only suppression, the updated main was configured and fully
built under TSan (including the new Phase 6 sources) and the full preset re-run on the same B390:
**53 passed / 0 failed / 0 skipped**, CTest exit **0**, 580.24 seconds. All private Weston window
and offscreen suites passed, with zero Vulkan validation warning/error messages and no
unsuppressed TSan warnings. This follow-up does not replace the original unsuppressed result.

A targeted audit ran the async pipeline-cache case with `print_suppressions=1`: the committed
rules exited 0 and reported **2 matches of `race:libvulkan_intel.so`**, with all 17 assertions
passing. Using only the original validation-layer lock-order suppression in a temporary file
reproduced one data-race report and exit 66. Its conflicting writes were again `memcpy` and
`mmap64` inside ANV, at offsets `0x6fbda` and `0xf741`, reached through the two pipeline workers.
No engine-frame suppression was introduced. This comparison verifies the observed report and
rule behavior; a library-wide rule cannot prove that every possible future driver race is benign.

The BC7 artifact discrepancy was subsequently isolated to a BC6H/BC7 C++ symbol collision in
CMP_Core; the fix and CPU regression are tracked separately in issue #6. No renderer-side
fallback or suppression was added for that defect.
