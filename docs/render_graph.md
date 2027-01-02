# Render Graph — Low-Level Design (Phase 3)

Status: implementation design for roadmap Phase 3 · 2026-12-07 · Charter §7–§8, §22

## Scope

`engine/render_graph` (L2) owns every GPU synchronization decision above the RHI: barriers,
image layouts, queue-family ownership transfers (QFOT), timeline waits between logical queues,
transient allocation and aliasing, dead-pass culling, and per-pass GPU timing. It depends on
`core` and `rhi` only and never sees Vulkan types. Hand-written barriers outside the graph are
forbidden (Charter §8.1); `rhi::CommandList::barrier()` stays public only as the graph's
backend.

## Frame Model

A `RenderGraph` is long-lived and rebuilt every frame: `reset()`, declare resources and passes,
`execute()`. Containers keep their capacity across frames, so steady-state declaration does not
allocate (AGENTS.md §4.5). Pass callbacks are stored inline (`PassCallback`, fixed capacity,
static-asserted), never in `std::function`.

1. **Declare** — transient textures/buffers (`createTexture`, `createBuffer`), imported
   resources with an explicit initial state (`importTexture`, `importBuffer`,
   `importAccelerationStructure`), passes with a logical queue and declared accesses, and
   outputs (`exportTexture`, `exportBuffer`) with a final state.
2. **Plan** (`compile()`, CPU only, unit-testable without a GPU) — culling, transient lifetimes
   and aliasing offsets, per-pass barrier lists, batch boundaries and semaphore waits.
3. **Execute** — create or reuse transient resources, record batches in plan order, submit.

## Resources and Accesses

Each write creates a new resource version; a reader depends on the producer of the version it
reads. Declaration order is therefore a valid topological order and is kept for execution.

`Access` enumerates graph-level uses (sampled read, storage read/write, color attachment, depth
attachment read/write, transfer src/dst, indirect read, acceleration-structure build
input/scratch/read/write, present, host read). Each maps to an `rhi::StageAccess` plus, for
textures, an `rhi::TextureLayout`; shader-stage accesses carry a stage mask (task, mesh,
fragment, compute). `IndirectRead` may carry stages as well: a pass that takes its group counts from a buffer
and also reads that buffer in its shader declares both as one use.

`StorageShared` is a storage write by passes that do not depend on each other's results: atomics, or texels of
their own. Consecutive passes that use a resource this way get no barrier between them; the next other use waits
for all of them.

Acceleration-structure storage is created with concurrent sharing across the used queue
families, so AS hand-offs between queues need only timeline waits and memory dependencies, no
QFOT.

An import names the last GPU use before the frame (`ResourceState`: access, shader stages,
queue). `Access::None` means there is no earlier GPU access to order against: host-written
buffers and fresh resources; a texture then starts `Undefined`, discarding its contents. An
import with defined contents must already be on the queue that uses it first, since the frame
has no pass on the old queue to release it from; acceleration structures (concurrent) may change
queue when the import carries a wait. Only imported resources are exported; transients live for
one frame.

A swapchain image is imported with `importSwapchainImage()` and exported with `Access::Present`.
All of its uses fall into one graphics batch, whose submission waits for the acquire and signals
presentation; its first transition is chained after the color-output stage.

## Culling

Sinks are exported resources and passes flagged `sideEffect` (readbacks, presentation). A pass
is live if it is a sink or produces a version read by a live pass. Dead passes are neither
recorded nor allocated for; their transients are never created.

## Barrier Derivation (per resource, in pass order)

State per resource: owning logical queue, last writer stages/access, accumulated reader stages
since the last write, current layout, last pass touching it on the owning queue.

- **Same queue**: read-after-read in the same layout merges reader stages without a barrier.
  Any write, or any layout change, emits a barrier whose source scope is the last write plus
  the accumulated reader stages (execution-only for write-after-read).
- **Queue change**: the release half is appended after the last pass that touched the resource
  on the old queue; the acquire half (with the layout transition) precedes the consuming pass;
  the consumer's batch waits on the producer batch's timeline value. The RHI collapses the
  release when both logical queues share a family.
- **Placement**: a barrier goes before the earliest pass that it may precede, behind the last use of the resource
  and joined with one that is already there. A pipeline barrier waits for all that came before it on the queue, so
  passes run at the same time only while no barrier lies between them.
- **Concurrent resources** (`TextureDesc::concurrent`, `BufferDesc::concurrent`, acceleration structures;
  `concurrent.cpp`): several queues use them at once, without ownership transfers. Their uses form epochs: reads in one
  layout, `StorageShared` uses, or one other write. The queues of an epoch wait for the epoch before, not for each
  other. They keep their transient memory to themselves.
- **Exports** are modelled as a terminal pseudo-pass on the export's queue, so a final queue or
  layout change uses the same path. Its barrier ends the batch, where no pass has to wait for it. A host-read export emits a barrier with a `Host` destination.

## Batches and Waits

Passes are grouped per logical queue into batches (one command list, one submission each).
When a pass on queue Q depends on a pass in batch B of queue R ≠ Q, B is closed (it signals R's
timeline) and Q's open batch gains a wait on B's value. If Q's open batch already holds passes, it
is closed first, even before B, so independent work recorded before the dependency neither waits nor
is submitted late. The renderer declares the TLAS build after the VisBuffer passes for that: they overlap,
where the GPU waited 0.5 ms for the build. The dependency is on the last pass touching the resource on R, reader or writer, so cross-queue
write-after-read hazards are ordered too. A batch only ever waits on batches that
are already closed, so submission order is always valid and wait-before-signal never occurs.
Batches are submitted in close order. Imported resources may carry a `SyncPoint` from an earlier
frame; it becomes a wait of the first batch that touches them.

## Transients and Aliasing

Transient lifetimes are intervals over live pass indices. Resources whose accesses all stay on
one logical queue are aliasing candidates; resources used on several queues get a private range.
Offsets come from first-fit interval packing over the RHI-reported size and alignment, inside
one memory block per frame slot (`kFramesInFlight` blocks), so frame N+1 never overwrites
memory frame N may still use. A resource placed over a previous occupant starts in `Undefined`:
the graph emits a global memory barrier from the occupants' last accesses to the first use and,
for textures, chains the `Undefined` transition after those accesses (stages and accesses, so a
write-only predecessor such as a color attachment is covered). Buffers and textures are packed in
separate regions and never alias each other: the texture region starts at the buffer end rounded
up to `max(bufferImageGranularity, largest texture alignment)`, so linear and optimal resources
never share a granularity page.

The physical resources are cached: if the next frame produces the same layout (descriptor,
offset, block size) for a slot, they are reused; otherwise the old ones are retired through the
RHI's deferred destruction. A plan that needs new blocks allocates those of every slot at once, so
a budget too small for them fails `execute()` before anything is submitted. `releaseTransients()`
retires all blocks for a caller about to allocate other memory of the category. Aliasing savings (sum of sizes vs. block size) are reported per
compile.

RHI additions: memory requirements for a `TextureDesc` / `BufferDesc`, memory blocks
(`createMemoryBlock`), and textures/buffers placed in a block at an offset
(`vmaCreateAliasingImage2` / `vmaCreateAliasingBuffer2`).

## Timing and Profiling

Every live pass is wrapped in `beginPass`/`endPass` (breadcrumbs and debug labels) and, on timed
queues, two timestamps. Once the RHI resolves a frame slot (kFramesInFlight frames later), the
graph publishes `PassTiming {name, queue, begin, end}` in device ticks. Device timestamps from all
queues share the device time domain; `rhi::Device::calibrateTimestamps()` maps them to the host
monotonic clock when `VK_KHR_calibrated_timestamps` is available. Timings of frame N are
published by the `execute()` of frame N + `kFramesInFlight`, which recycles the same slot.
`execute()` runs at most once per device frame. Timestamps the device left unwritten (zero) are
never published.

Tracy (pinned release, BSD-3-Clause) is behind `KAGAMI_ENABLE_TRACY` (off by default):
`core` exposes CPU zone macros, and the graph forwards resolved pass timings as Tracy GPU zones
(one GPU context per timed queue, with the queue index as context id since the engine owns every
GPU context in the process; context announcement and query ids are process-wide, so several
graphs share the contexts). A context starts at a calibrated device time when supported,
otherwise at its first published timestamp; there is no periodic recalibration, so clock drift
over long captures is not corrected. The client is not built on demand: events are buffered until
a profiler connects, which keeps GPU contexts announced before the connection valid. The
`profile` preset (RelWithDebInfo) builds with Tracy enabled. Captures are supporting evidence,
not a test gate (Charter §22).

## Tests

`tests/render_graph/render_graph_unit_test.cpp` (CPU plan) and
`tests/render_graph/render_graph_gpu_{sync,aliasing}_test.cpp` (`render_graph.gpu.{sync,gpuav}`, plus
`.transfer_queue` variants with `RADV_PERFTEST=transfer_queue`). The Phase 2 suites in
`tests/rhi/` record through the graph as well.

- CPU plan tests (no GPU): diamond dependencies, culled branches, cross-queue producer/consumer
  (barrier halves and waits), aliasing intervals, exports.
- GPU tests in both validation passes: the Phase 2 exit scenarios rewritten on the graph (no
  manual barriers remain), cross-family ownership on default RADV and, if stable, with
  `RADV_PERFTEST=transfer_queue`, an aliased-transient graph with a measured memory reduction, and
  an async-compute / graphics overlap assertion from pass timestamps.
