# Fiber-Based "Everything Is a Job" Architecture

This document describes an engine architecture built on a **fiber-based job system**, the model the Naughty Dog engine popularized (Christian Gyrling, *Parallelizing the Naughty Dog Engine Using Fibers*, GDC 2015, also covered in Jason Gregory's *Game Engine Architecture*). It adapts that model to a **data-oriented engine** whose target workload is a **large-scale RTS with hundreds of thousands of units** that holds a stable frame rate during the biggest battles.

It follows on from `taskAndEventSystemArchitecture.md`, which compared execution models. This document takes Option D (fibers) as the chosen direction and works it out in detail.

---

# 1. Vision and Targets

## 1.1 Targets

| Target | Value (initial working numbers) |
|---|---|
| Units simulated | 100 000 – 500 000 |
| Cores | Scales from 8 to 64+ hardware threads, no code changes |
| Frame rate | 60+ fps presentation; stable frame time |
| Frame time variance | No spikes when a large battle starts: the 99th percentile frame time close to the median |
| Multiplayer | Deterministic lockstep (the standard RTS model) |

## 1.2 Why large RTS battles cause frame drops

Large battles in games like Cossacks 3 are known for heavy frame drops. Without access to that game's source, these are the usual causes in large-scale RTS engines. Each one is something this architecture is designed against:

| Typical cause | Why it spikes | Answer in this architecture |
|---|---|---|
| Simulation mostly on one thread | Battle cost grows with unit count; other cores sit idle | Everything is a job; all simulation kernels are data-parallel |
| Per-object `update()` with virtual calls and pointer chasing | Cache misses dominate; cost per unit is high and unpredictable | Batch kernels over SoA arrays (section 5) |
| O(n²) target search and collision checks | Battles create dense clusters, where cost explodes | Spatial grid rebuilt each tick, O(n) neighbour queries (section 6) |
| Pathfinding requests in bursts (one big army order = thousands of A* searches) | Huge spikes in the frame where the order is issued | Flow fields shared by groups, hierarchical paths, budgeted background jobs (section 6) |
| Allocation churn (projectiles, corpses, effects, messages) | Heap contention and fragmentation | Tagged frame heaps, pools, no per-unit allocation (section 4) |
| Rendering cost per unit (draw calls, CPU animation) | CPU-bound submission | GPU instancing / GPU-driven rendering, parallel instance data building (section 6.8) |
| Everyone does everything every tick | Cost proportional to *all* units even when most are idle | Simulation LOD, staggered updates, sleeping units (section 6.6) |

## 1.3 Core principles

1. **Everything is a job.** The game loop, every system, every batch, every frame stage. No engine thread except workers and a few I/O threads.
2. **No worker thread ever blocks.** Waiting suspends a *fiber*, never a thread.
3. **Data-oriented.** Systems are kernels over contiguous arrays; parallelism comes from splitting the data, not from running different objects on different threads.
4. **Frame-centric memory.** Most memory lives exactly as long as a frame stage, and is freed in bulk.
5. **Frames in flight.** Simulation, render preparation and the GPU work on different frames at the same time.
6. **Deterministic simulation.** Results don't depend on core count or scheduling (required for lockstep multiplayer, and very valuable for debugging).
7. **Bounded work per frame.** Expensive work is amortized, time-sliced, and budgeted instead of done all at once.

---

# 2. Fiber Job System

## 2.1 Overview

```
            ┌──────────────── Job queues (per priority) ────────────────┐
            │  HIGH        NORMAL        LOW / BACKGROUND               │
            └──────┬────────────┬─────────────┬─────────────────────────┘
                   │            │             │
  ┌─────────┐ ┌─────────┐ ┌─────────┐ ┌─────────┐        ┌───────────────┐
  │Worker 0 │ │Worker 1 │ │Worker 2 │ │Worker N │        │  Fiber pool   │
  │(main th)│ │ pinned  │ │ pinned  │ │ pinned  │ ◄────► │ 64 KB × ~160  │
  │ fiber   │ │ fiber   │ │ fiber   │ │ fiber   │        │ 512 KB × ~32  │
  └─────────┘ └─────────┘ └─────────┘ └─────────┘        └───────────────┘
        ▲                                                ┌───────────────┐
        └──── resumable fibers (wait list → ready) ◄──── │  Counters     │
                                                         └───────────────┘
  I/O threads (not workers): file, network, blocking OS calls → signal counters
```

- **Workers:** one per hardware thread you want to use (or one per physical core, see section 9), each pinned to its core. The main thread becomes worker 0.
- **Fibers:** user-mode execution contexts with their own stacks. A job always runs *on a fiber*. When it waits, its fiber is parked and the worker switches to a fresh fiber that picks up the next job.
- **Fiber pool:** a fixed number of preallocated fibers. Two size classes are enough: small stacks for most jobs, large stacks for the few that need deep recursion. The Naughty Dog engine used 160 fibers with 64 KB stacks and 32 with 512 KB.
- **Counters:** atomic integers that jobs decrement when they finish. Waiting is always on a counter reaching a value.
- **I/O threads** are the only non-worker threads. They perform blocking calls and then decrement counters, which wakes the waiting fibers.

## 2.2 API sketch

```cpp
enum class Priority : u8 { High, Normal, Low, Count };

struct JobDecl
{
    void (*entry)(JobContext&, void* param);
    void* param;
    Priority priority = Priority::Normal;
    Affinity affinity = Affinity::Any;     // Any | MainThread | specific worker
    StackClass stack = StackClass::Small;
};

struct Counter { std::atomic<i32> value; /* + wait list head */ };

void     runJobs(const JobDecl* jobs, u32 count, Counter* counter); // counter += count
void     waitForCounter(Counter* counter, i32 target = 0);          // suspends the fiber
void     yieldJob();                                                // requeue self at its priority

template<class F>
void     parallelFor(Range range, u32 grain, F&& kernel, Counter* counter);
```

Code reads as sequential even though it suspends:

```cpp
void simulateTick(JobContext& ctx, void* p)
{
    auto& tick = *static_cast<TickParams*>(p);

    Counter grid {};
    parallelFor(tick.units.range(), 4096, buildGridKernel, &grid);
    waitForCounter(&grid);                 // fiber parks; worker runs other jobs

    Counter combat {}, movement {};
    parallelFor(tick.units.range(), 2048, targetingKernel, &combat);
    parallelFor(tick.units.range(), 4096, steeringKernel, &movement);
    waitForCounter(&combat);
    waitForCounter(&movement);
    ...
}
```

## 2.3 Job queues

| Choice | Description | Notes |
|---|---|---|
| **Global queue per priority** (Naughty Dog) | One MPMC queue per priority, shared by all workers | Simple, and priorities are global and exact. At 64+ threads, contention on the shared queue becomes visible. A bounded **lock-free MPMC ring** (Vyukov) helps. |
| **Per-worker deques + stealing** | Chase–Lev deque per worker per priority; steal when empty | Scales best; LIFO local execution keeps caches warm. Priorities are only per-worker, so a worker checks its higher-priority queues and steals high-priority work before running low-priority work. |
| **Hybrid** (recommended) | Per-worker deques for jobs spawned by jobs (most of them), global MPMC rings for injected work (I/O completions, timers, main-thread-affine jobs) | Hierarchical stealing order: own deque → same-CCX/L3 neighbours → everyone (section 9) |

Plus one **affinity queue per worker** for jobs that must run on a specific thread (window/OS calls on the main thread, a GL context thread).

## 2.4 Counters and the wait list

```
waitForCounter(c, target):
    if c.value == target: return                          // fast path
    fiberSelf.waitingOn = (c, target)
    switchToNewFiber(onSwitched = registerWaiter(fiberSelf, c))
    // ...resumed here later, possibly on a different worker thread

on job completion:
    if c.value.fetch_sub(1) - 1 == target-of-some-waiter:
        move those waiting fibers to the ready queue (resumable fibers run before new jobs)
```

Points that need care:

1. **Register after the switch.** A parked fiber must not be resumable until its context has been fully saved. If it is put on the wait list *before* switching away, another worker can resume it while its registers are still being written: two threads on one stack. The standard fix (used by the Naughty Dog engine) is that the *new* fiber, right after the switch, registers the old one as waiting ("post-switch action").
2. **Lost wake-ups.** The counter can reach the target between the check and the registration. After registering, re-check the counter and make the fiber ready immediately if it's already satisfied. Alternatively, keep the waiter list in the counter and use a CAS protocol with a "done" state.
3. **Resumed fibers have priority.** A ready (previously waiting) fiber runs before new jobs. It holds a stack, and finishing it frees that stack for reuse.
4. **Counters are cheap objects.** They usually live in the waiting job's stack frame or in frame memory. The waiter must not return before the counter reaches the target and every job using it has finished touching it.

## 2.5 Fiber switching implementation

| Option | Notes |
|---|---|
| Hand-written assembly per ABI (x64 SysV, Win64, ARM64) | Fastest (a few ns); saves only callee-saved registers. Reference: boost.context `fcontext`, marl, minicoro. |
| `boost.context` (fcontext) | Proven, portable, assembly-based. A good default dependency. |
| Windows Fibers (`ConvertThreadToFiber`, `SwitchToFiber`) | Official on Windows; slightly slower; Windows only. |
| `ucontext` (POSIX) | Saves the signal mask with a syscall, so it's too slow. Avoid. |

Fiber stacks get **guard pages** in debug builds, so a stack overflow crashes immediately instead of corrupting a neighbouring stack.

## 2.6 The fiber programming model: rules

| Rule | Why |
|---|---|
| **Don't hold an OS mutex across `waitForCounter`/`yieldJob`** | The fiber may resume on another thread, which then unlocks a mutex it doesn't own (undefined behaviour). It also blocks a worker. Use job-aware locks: spin briefly, then wait on a counter. |
| **No `thread_local` state across waits** | After resuming, the fiber can be on a different thread. Read thread-local data (worker index, per-worker allocators) again after every wait. The compiler may cache TLS addresses across calls, so access it through a non-inlined function. |
| **No blocking OS calls in jobs** | File reads, sleeps and condition variables block the worker. Send them to I/O threads and wait on a counter. |
| **No reclamation guards across waits** | The EBR and hazard pointer domains index per-thread state by `ThreadId`. A guard taken on worker 3 and released after resuming on worker 7 corrupts both slots. Guards must start and end inside one non-suspending section. Assert this in debug builds: count open guards per fiber and fail on `waitForCounter` if the count is not zero. |
| **Keep stacks shallow** | Small stacks are the common case. Recursive or deep code gets the large stack class. |
| **Long jobs yield** | A job is never preempted. Background work must call `yieldJob()` periodically or be split into chunks. |

## 2.7 Debugging and tooling

- Name every fiber and job. Integrate with a profiler that understands fibers (Tracy has fiber support) from the very start. The timeline view of all workers is the main tool for finding idle gaps.
- Crash handling must dump **all fibers' stacks**, not just the OS threads' stacks.
- A **single-worker mode** (one thread, still fibers) and an **inline mode** (no fibers: `waitForCounter` runs jobs until done) make bugs reproducible.
- ThreadSanitizer doesn't understand custom fiber switches unless annotated (`__tsan_create_fiber` / `__tsan_switch_to_fiber`). ASan also needs fiber-switch annotations (`__sanitizer_start_switch_fiber`).

---

# 3. The Frame: Everything Is a Job

## 3.1 Frames in flight

The Naughty Dog model splits each frame into stages that run in a pipeline:

```
time ──────────────────────────────────────────────────────────────►
           │ frame N       │ frame N+1     │ frame N+2     │
Game/Sim   │ sim  N        │ sim  N+1      │ sim  N+2      │
Render CPU │ render N-1    │ render N      │ render N+1    │
GPU        │ gpu  N-2      │ gpu  N-1      │ gpu  N        │
```

- Each stage is a job (or a tree of jobs) working on its own **`FrameParams`**, a struct that holds everything that frame needs: input snapshot, simulation output, visible instances, command buffers, the frame's memory tags.
- `FrameParams` live in a small ring (for example 4–16 entries). A frame's slot is reused only after all its stages, including the GPU, have finished.
- More stages in flight means higher throughput but higher input latency. For an RTS (mouse orders, no twitch aiming) one extra frame is usually acceptable. Make the number of frames in flight configurable.

## 3.2 The game loop as a job

```cpp
void gameLoop(JobContext& ctx, void*)            // the first job, runs on worker 0
{
    for (u64 frame = 0; running; ++frame)
    {
        FrameParams& fp = frames[frame % FramesInFlight];
        waitForCounter(&fp.retired);              // slot free: stages of frame-FramesInFlight finished

        fp.begin(frame);                          // reset tagged heaps for this slot, snapshot input
        runJobs(&pollOsJob, 1, &fp.input);        // affinity: main thread
        waitForCounter(&fp.input);

        runJobs(&simStageJob, 1, &fp.sim);        // simulation ticks due for this frame
        waitForCounter(&prevFrame().sim);         // render needs the previous sim result
        runJobs(&renderStageJob, 1, &fp.render);  // render prep of the previous frame's state
        // the GPU stage is kicked by render; it signals fp.retired when the GPU fence passes
    }
}
```

The "pipeline of controllers" becomes **code in the stage jobs**. It is still data-driven in what it processes, but the control flow is plain C++ that spawns and waits. YAML stays for content (scene graph, unit types, maps), which matches the decision to stop configuring the pipeline in YAML.

## 3.3 Simulation ticks vs. render frames

An RTS simulation doesn't need the display rate. Lockstep RTS games typically simulate at a fixed **10–30 ticks per second** and interpolate for rendering.

```
render frames:  |f|f|f|f|f|f|f|f|f|f|f|f|   (60–144 Hz, interpolated)
sim ticks:      |   tick t  |  tick t+1 |   (e.g. 20 Hz = 50 ms)
```

This decoupling is a powerful **anti-spike tool**:

- A tick's work doesn't have to fit in one render frame. Tick `t+1` can be computed **in the background across several render frames** while those frames render interpolations between `t-1` and `t`.
- Simulation jobs run at normal priority on the cores not needed by render preparation. If a battle makes a tick expensive, the frame rate stays smooth as long as the tick finishes within its tick interval.
- When a tick is late, presentation keeps interpolating or holds the last state. The game slows down slightly instead of dropping frames, and lockstep tolerates this through its input delay.

---

# 4. Memory Architecture

## 4.1 Tagged frame heaps

Following the Naughty Dog design: memory is allocated in large blocks (e.g. 2 MB) from a block pool, each block **tagged** with an owner like `(frame N, Sim)` or `(frame N, Render)`.

- Each worker allocates linearly from its own current block for the tag, so there's no contention and allocation costs a few instructions.
- When a stage of frame N is done, `freeTag(N, stage)` returns every block with that tag to the pool in O(blocks).
- Nothing in a tagged heap needs individual frees, reference counting or EBR.

| Memory class | Lifetime | Allocator |
|---|---|---|
| Job params, temporary arrays, message streams | One stage of one frame/tick | Tagged heap `(frame, stage)` |
| `FrameParams` contents (visible lists, instance data) | Frames in flight | Tagged heap `(frame, Render/GPU)` |
| Simulation state (unit SoA arrays) | Persistent, double-buffered per tick | Preallocated arrays with capacity for the max unit count |
| Units, projectiles, effects | Created/destroyed during play | Pools + free lists, indices with generation |
| Assets | Load to unload | Asset allocator; reclaimed through frames-in-flight QSBR |
| Shared lock-free structures (job queues, handler tables, caches) | Persistent | Nodes from pools; reclamation section 4.2 |

## 4.2 Where reclamation schemes still matter

With frames in flight, the "frame boundary" from the previous document becomes **"a frame slot is retired"**:

- **Frames-in-flight QSBR** for most shared structures. Something retired in frame N is freed when frame `N + FramesInFlight` retires, because no stage of frame N can still be running.
- **EBR guards** only for short accesses from code outside the frame pipeline (background jobs), never held across a wait (section 2.6).
- **Hazard pointers** for long-lived background jobs that traverse shared lock-free structures.
- **Reference-counted immutable snapshots** for large data shared with background jobs (navigation data, terrain).

**Fibers change the reclamation design.** The current EBR and hazard pointer domains identify participants by `ThreadId`. With fibers, two options:

1. Keep per-*worker* slots and **forbid guards across waits** (debug assertion). This is simple and almost always enough, because guarded sections are short.
2. Make the participant the *fiber* (slots per fiber in the pool). This allows guards across waits, but a parked fiber holding a guard stops EBR from advancing. Rarely worth it.

Option 1 is recommended.

---

# 5. Data-Oriented Systems ("Controllers")

## 5.1 A system is a kernel, not an update loop over objects

```cpp
// Not this: per-object virtual update
for (Unit* u : units) u->update(dt);

// This: a kernel over a batch of contiguous arrays, spawned as many jobs
void integrateKernel(const Batch& b, const UnitsSoA& prev, UnitsSoA& next, float dt)
{
    for (u32 i = b.begin; i < b.end; ++i)          // SIMD-friendly, no branches on type
    {
        next.posX[i] = prev.posX[i] + prev.velX[i] * dt;
        next.posY[i] = prev.posY[i] + prev.velY[i] * dt;
    }
}
```

A system then looks like:

```cpp
void MovementSystem::run(JobContext& ctx, TickParams& tick)
{
    Counter done {};
    parallelFor(tick.units.range(), /*grain*/ 4096,
                [&](Batch b){ integrateKernel(b, tick.prev, tick.next, tick.dt); }, &done);
    waitForCounter(&done);
}
```

## 5.2 Data layout

| Technique | Purpose |
|---|---|
| **SoA** (structure of arrays) per unit table | Kernels touch only the fields they need; SIMD-friendly; maximum use of memory bandwidth |
| **Hot/cold split** | Position, velocity, health, state in hot arrays; names, rarely used stats in cold tables |
| **Chunking** (e.g. 16 KB chunks or batches of 1024–4096 units) | Natural job granularity; chunks fit in L1/L2 |
| **Indices + generations instead of pointers** | Stable, compact references; detects stale handles (dead units) |
| **Quantization** | 16-bit or fixed-point positions and velocities where precision allows: halves memory bandwidth, which is the real limit at 100k+ units |
| **Sorting by spatial cell** (periodically) | Units close in space are close in memory, so neighbour queries hit the cache |
| **Compaction / swap-remove** | Arrays stay dense when units die; no holes to skip |

**On EnTT:** a generic ECS is convenient for heterogeneous scene objects, but for hundreds of thousands of mostly uniform units, **dedicated SoA unit tables** with explicit kernels usually beat a generic ECS. They give control over layout, chunking, sorting and SIMD. A reasonable split is EnTT (or similar) for scene and gameplay objects, and dedicated tables for mass units, projectiles and particles.

## 5.3 Avoiding races without locks

1. **Double-buffered tick state.** Kernels read `prev` (tick `t`) and write `next` (tick `t+1`). Reads never conflict with writes, and the order of jobs within a phase doesn't matter. Swap at the end of the tick.
2. **Gather, don't scatter.** Each job writes only to the units in its own batch, and reads whatever it needs about others from `prev`.
3. **Interactions as message streams.** When a unit affects *another* unit (damage, kills, collisions), the job appends a message (`{target, source, amount}`) to its own **per-job output buffer** in the tagged heap. A later phase sorts or buckets messages by target and applies them per target batch. This is deterministic and lock-free (section 7).
4. **Structural changes are deferred.** Spawns and deaths are recorded per job and applied at the end of the tick in a deterministic order.
5. **Phases are separated by waits.** A system is a sequence of parallel phases (`parallelFor`, then `waitForCounter`). Each phase follows the rules above.

## 5.4 Job granularity

- Aim for jobs of roughly **20–200 µs**. Fiber and queue overhead is a few hundred nanoseconds per job, so smaller jobs waste time and bigger jobs balance load poorly.
- Create **at least 4–8 times as many jobs as workers** per phase so stealing can balance uneven costs (units in combat cost more than idle ones).
- **Grain size is based on data size, not on worker count.** That keeps job boundaries, and so results, identical on 8 and 64 cores (section 7).

---

# 6. RTS Subsystems at Scale

## 6.1 Spatial partitioning

- A **uniform grid** (or hashed grid for huge maps) rebuilt every tick in parallel with a **counting sort**: parallel histogram of units per cell → prefix sum → parallel scatter of unit indices. This is O(n), cache-friendly and deterministic.
- Every neighbour query (targeting, avoidance, area damage, vision) uses the grid. Nothing in the simulation is O(n²).

## 6.2 Target acquisition and combat

- Only units that need a target search for one, and searches are **staggered**: unit `i` searches on ticks where `(i + tick) % k == 0`, unless it has just lost its target.
- Ranged attacks create projectiles (pooled SoA) or resolve hits directly. Damage goes through message streams (section 5.3). Deaths are deferred to the end of the tick.

## 6.3 Pathfinding

The biggest source of spikes in RTS games. Several techniques combined:

- **Hierarchical pathfinding** (HPA*-style clusters) for long-distance routes.
- **Flow fields** for group movement: one field per destination (or per formation target), shared by thousands of units, instead of thousands of A* searches. (Elijah Emerson, *Crowd Pathfinding and Steering Using Flow Field Tiles*, Game AI Pro, the approach used in Supreme Commander 2.)
- Path requests are **background jobs with a budget**. They are queued, served over several frames, and their results are delivered into the simulation at a defined tick. Units start moving toward the goal immediately with a coarse path while the fine path is computed.
- Caching of common routes and flow fields per region.

## 6.4 Local movement and formations

- Steering and local avoidance (separation, simplified velocity obstacles) via grid neighbours, as a SIMD kernel.
- **Formations** (central to Cossacks-style gameplay) as entities with slot offsets. Units follow their slot targets, so ordering 10 000 soldiers costs one path for the formation plus a cheap per-unit slot-following kernel.

## 6.5 Vision and fog of war

- Per-team visibility grids updated incrementally (only units that moved across a cell boundary), in parallel per team or per map region. Results are bit sets, cheap to query from other kernels.

## 6.6 Simulation level of detail

- **Idle and sleeping units** (no order, no enemy nearby) skip most kernels. Wake-ups are triggered by events in their grid cell.
- **Far or off-screen units** can run cheaper behaviours in some subsystems (animation, effects). The deterministic simulation itself stays identical for everyone; LOD applies to presentation and non-deterministic layers.
- **Amortized updates:** non-urgent work (morale, AI re-evaluation, regeneration) runs on a fraction of the units each tick.

## 6.7 Animation

- The CPU computes only animation *state* (clip, time, blend) in a SoA kernel.
- Skinning runs on the GPU. For crowds, use **vertex animation textures** or baked skeletal animation textures with instancing, so a soldier costs a few bytes of instance data.

## 6.8 Rendering

- **GPU-driven rendering:** per-frame instance buffers built in parallel by render jobs (each job writes its own range of a persistently mapped buffer from the frame's tagged memory), plus compute-shader culling and indirect multi-draw.
- **The OpenGL limit:** one context = one submitting thread. With GL, keep submission on a single affine job and do all preparation in parallel, which works well when draws are few and large (multi-draw indirect). For many-core scaling of submission itself, Vulkan or D3D12 (parallel command buffer recording) is the long-term path.
- Projectiles, particles and effects are SoA plus GPU simulation where possible.

## 6.9 Audio

- Thousands of simultaneous combat sounds are aggregated: voice limiting and priority, "battle ambience" layers driven by unit density in grid cells, rather than one voice per musket shot.

---

# 7. Determinism and Lockstep Multiplayer

Large RTS games almost always use **deterministic lockstep**: players exchange only commands, and every machine simulates identically (Terrano & Bettner, *1500 Archers on a 28.8: Network Programming in Age of Empires and Beyond*, 2001). A multithreaded simulation must therefore produce **bit-identical results regardless of core count and scheduling**.

| Rule | How |
|---|---|
| Job boundaries independent of the machine | Partition data by fixed grain size, never by worker count |
| Disjoint writes | Gather pattern, double-buffered state (section 5.3) |
| Ordered merges | Per-job message buffers concatenated in job-index order, or sorted by `(target, source, sequence)` before applying |
| Ordered reductions | Fixed-shape reduction trees over the fixed partitions; no "whoever finishes first adds first" |
| Deterministic arithmetic | Fixed-point for simulation state, *or* tightly controlled floats: same compiler flags, no FMA contraction (`-ffp-contract=off`), no fast-math, no unordered SIMD reductions; cross-platform float determinism is fragile, so fixed-point is safer |
| Deterministic randomness | Counter-based RNG: `random(seed, tick, unitId, purpose)` (e.g. a SplitMix/Philox-style hash), never a shared RNG state |
| Deterministic structural changes | Spawns/deaths applied in sorted order at the end of the tick; ID allocation deterministic |
| Desync detection | Checksum of simulation state per tick (or every k ticks), exchanged between peers |

Everything **outside** the simulation (rendering, audio, UI, effects, presentation LOD) doesn't need to be deterministic and can use the fastest approach.

A deterministic simulation also makes multithreading bugs reproducible: record commands, replay, and compare checksums between 1-worker and N-worker runs.

---

# 8. Events in a Data-Oriented, Fiber World

In a data-oriented engine, most "events" stop being callbacks and become **data streams**:

| Kind | Representation | Consumer |
|---|---|---|
| Simulation interactions (damage, death, collision, "arrived at goal") | Per-job message arrays in the tick's tagged heap, merged deterministically | The *next phase* of a system, as a batch kernel |
| Player commands | Lockstep command queue per tick (from input and network) | Command-application phase at the start of a tick |
| External OS/device events (window, input, file watcher) | Rings filled by the main thread / I/O threads | Input stage job |
| Results of background jobs (paths, loaded assets) | Mailbox ring per consumer system | Integration phase at a defined tick or frame |
| Engine/tool/UI notifications (low frequency) | Classic subscription with callbacks, copy-on-write handler table | Called at defined points; heavy handlers spawn jobs |

Consequences for the event system design:

- High-frequency gameplay events never go through a generic dispatcher with per-handler indirect calls. They are arrays processed by kernels, which is orders of magnitude faster and deterministic.
- The callback-based event system (the successor of `events.h`) is still useful, but only for low-frequency engine and UI events. There its earlier design notes apply: copy-on-write handler tables, RAII subscriptions, delivery at the next drain point.
- Event handlers are allowed to spawn jobs, and with fibers they may also wait for those jobs inline.

---

# 9. Many-Core Hardware Considerations

| Topic | Guidance |
|---|---|
| **CCX / CCD / L3 domains** (AMD) and tiles (Intel) | Hierarchical stealing: steal from workers sharing the L3 first. Keep the data of one phase in one domain where possible. |
| **Hybrid CPUs** (P-cores and E-cores) | Frame-critical workers on P-cores; background jobs preferred on E-cores. Detect topology at startup. |
| **SMT** (hyper-threading) | SIMD-heavy kernels may not benefit from two workers per core. Make "workers per core" configurable and measure. |
| **Memory bandwidth** | At 100k+ units, kernels are often bandwidth-bound: compact SoA, quantization, fewer passes over the data (fuse kernels), prefetch-friendly linear access. |
| **False sharing** | Per-worker data padded to cache lines; counters on their own lines; per-job output buffers rather than shared appends. |
| **NUMA** (workstations, Threadripper) | Allocate a worker's tagged-heap blocks from its own NUMA node. |
| **Topology-independent results** | Hardware tuning must never change job boundaries in the simulation (section 7). |

---

# 10. Long-Running and Background Work

The fiber system handles it with the same API:

- **Low-priority jobs** run when no frame or simulation work is available, so they fill idle gaps on every core.
- **Cooperative yielding:** long jobs call `yieldJob()` every ~0.1–0.5 ms or split themselves into chunks. A job is never preempted, so a background job that doesn't yield can delay frame work.
- **Waiting on I/O** is natural: a job issues a read to an I/O thread and `waitForCounter`s the request's counter, costing no thread.
- **Isolation rules** (from the previous document) still apply: background jobs work on copies or immutable snapshots, return results through mailboxes, check cancellation tokens and generation handles, and hold no EBR guards across yields or waits.
- **Optional dedicated background workers** on E-cores, with a lower OS priority, as a safety valve if cooperative yielding isn't enough.

---

# 11. Risks and Mitigations

| Risk | Mitigation |
|---|---|
| Fiber bugs are hard to debug (stack confusion, resumes on wrong thread) | Single-worker and inline modes; fiber-aware profiler; fiber stack dumps in crash handler; sanitizer annotations |
| TLS and mutex misuse across waits | Lint rules and code review; debug assertion "OS lock held across wait"; per-worker data accessed through a non-inlined accessor |
| Stack overflows in small fibers | Guard pages in debug; stack-usage watermarks; large-stack class for known-deep jobs |
| Third-party libraries that block or use TLS (physics, scripting, audio) | Run them on dedicated affine jobs or their own threads; never call blocking APIs from regular jobs |
| Lockstep desync from nondeterminism | Fixed-point sim, checksums every tick, automated 1-vs-N worker replay tests |
| Memory bandwidth limits scaling before core count does | Profile bytes per unit per tick; quantize; fuse kernels |
| Complexity of the whole system | Build in layers (section 12), each layer tested and benchmarked on its own |

---

# 12. Roadmap

1. **Fiber core.** Context switching (boost.context or own asm), fiber pool with two stack classes, workers pinned to cores, main thread as worker 0. Benchmark switch cost.
2. **Job queues and counters.** Global MPMC per priority first (simplest, matches Naughty Dog), then per-worker Chase–Lev deques with stealing. Correct wait list with post-switch registration. Stress tests: millions of tiny jobs, deep wait chains.
3. **Tagged heaps and `FrameParams` ring.** Frames-in-flight QSBR for shared structures; debug assertion for guards held across waits.
4. **Game loop as a job.** Move the current controllers into stage jobs; keep behaviour identical in single-worker mode.
5. **Unit SoA tables and kernels.** Spatial grid via counting sort, movement, targeting with message streams, double-buffered tick state; deterministic tick with checksum.
6. **Sim tick / render frame decoupling** with interpolation; tick computed across frames.
7. **RTS systems at scale.** Flow fields and hierarchical paths, formations, simulation LOD, vision grids.
8. **Render pipeline.** Parallel instance building, GPU-driven culling and drawing; evaluate Vulkan or D3D12 for parallel submission.
9. **Tooling throughout.** Profiler timeline, replay-based determinism tests, a benchmark scene with 100k → 500k units tracking the 99th-percentile frame time.

---

# 13. Summary

- **Fibers + counters** make every piece of work a job and keep all cores busy, while code stays sequential to read: spawn, wait, continue.
- **Data-oriented kernels over SoA arrays**, with gather-style writes, double-buffered tick state and message streams for interactions, give lock-free parallelism that is also **deterministic**, which lockstep RTS multiplayer requires.
- **Tagged frame heaps and frames in flight** make most memory management free. Reclamation schemes are needed only for a few shared structures, and guards must never be held across a fiber wait.
- **Decoupling simulation ticks from render frames**, together with flow fields, a spatial grid, staggered updates and budgeted background pathfinding, removes the typical sources of RTS battle frame drops.
- Build it in layers, measure each one, and keep single-worker and replay modes as the safety net.

---

# References

- C. Gyrling, *Parallelizing the Naughty Dog Engine Using Fibers*, GDC 2015.
- J. Gregory, *Game Engine Architecture* (3rd ed.), chapters on concurrency and the game loop.
- N. Tatarchuk et al., *Destiny's Multithreaded Rendering Architecture*, GDC 2015.
- E. Emerson, *Crowd Pathfinding and Steering Using Flow Field Tiles*, Game AI Pro, 2013.
- M. Terrano, P. Bettner, *1500 Archers on a 28.8: Network Programming in Age of Empires and Beyond*, 2001.
- D. Chase, Y. Lev, *Dynamic Circular Work-Stealing Deque*, SPAA 2005.
- D. Vyukov, *Bounded MPMC queue*, 1024cores.net.
- Implementations worth reading: boost.context, marl (Google), FiberTaskingLib, enkiTS.
