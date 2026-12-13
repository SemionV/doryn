# Task and Event System Architecture: Design Exploration

This document reasons about the architecture of a multicore task system and event system for the engine. It doesn't fix a design. It sets out the problem space, the main options and their trade-offs, and a recommended direction, with open questions where no answer is obvious yet.

---

# 1. Starting Point and Goals

## 1.1 What exists today

- **Pipeline of controllers.** `PipelineService` walks a tree of pipeline nodes configured in YAML (`scenes/root.yaml`). Each node has a controller or update function and an optional trigger. The trigger decides how often the node runs in a frame: `TimeFrameTrigger` gives a fixed-timestep simulation branch that can run 0..N times per frame.
- **Typical node order.** `events` → `update` (acceleration → movement → transform → state snapshot) → `render-views` → `console-flush` → `pump-window-events`.
- **Single-threaded execution.** All controllers run on the main thread, one after another.
- **Events.** Immediate dispatch plus mutex-based double buffers drained once per frame. Background threads (stdin, file watcher) only produce events. See `docs/analysis/eventsLibraryAnalysis.md`.
- **Memory reclamation.** EBR and hazard pointer domains exist, and a lock-free Treiber stack uses them.

## 1.2 Goals

1. **Use all cores.** Keep every worker busy during the frame and avoid idle gaps between systems.
2. **Keep the pipeline configurable.** Systems (controllers) and their ordering stay data-driven in YAML.
3. **Support bursts of fine-grained tasks.** Controllers and event handlers can spawn many small tasks, and those tasks can spawn more.
4. **Clear frame boundary.** All frame-scoped work is guaranteed finished at a known point, where the engine can run sequential work: reclaim memory, apply structural changes, swap buffers, hot-reload.
5. **Long-running and detached work** (streaming, path planning, procedural generation, compilation, I/O) that crosses frame boundaries without blocking frames or corrupting frame state.
6. **No data races by construction** rather than by discipline, with debug-time checks where construction isn't enough.
7. **Hot reload and extensions** keep working: controllers and handlers can come from libraries that get unloaded.

---

# 2. Vocabulary

| Term | Meaning in this document |
|---|---|
| **Frame** | One iteration of the main loop, from frame begin to frame end. |
| **Stage** | A step of the frame pipeline that one or more controllers belong to (e.g. *input*, *simulation*, *extract*, *render*). Stages are ordered or form a DAG. |
| **Controller / system** | A configurable unit of engine logic. It runs in a stage and may spawn tasks. |
| **Task** | A small unit of work run by a worker thread. Not preempted; runs to completion. |
| **Task group / counter** | An atomic count of outstanding tasks. Reaching zero signals completion and can trigger continuations. |
| **Sync point** | A place where execution must wait until a set of tasks has finished. |
| **Frame task** | A task that must finish before the frame ends. |
| **Long-running task** | A task or task chain that may span several frames. |
| **Detached task** | A task nobody waits for, such as logging or telemetry. |
| **Frame boundary** | The sync point after which no frame task is running. The quiescent point of the frame. |

---

# 3. Execution Models: Options

How systems are mapped onto cores is the biggest decision. Five common families exist.

## 3.1 Option A: Thread per system

The engine has a dedicated render thread, physics thread, audio thread, and so on, which communicate through queues.

| Pros | Cons |
|---|---|
| Simple mental model; each system owns its data | Doesn't scale: parallelism is fixed by the number of systems, not cores |
| Easy to retrofit | Load imbalance; some threads idle while others are the bottleneck |
| Natural for systems with real thread-affinity needs (OpenGL context, audio callback) | Cross-thread communication everywhere; latency and copying |

**Verdict:** Good only for the few systems that *must* own a thread: windowing and OS events on the main thread (required by macOS), the GPU submission context, the audio device callback. It doesn't work as the general model.

## 3.2 Option B: Sequential pipeline + fork-join inside controllers

The pipeline stays sequential. Each controller parallelizes internally (`parallel_for` over entities) and waits for its own tasks before returning.

| Pros | Cons |
|---|---|
| Smallest change from today | A barrier after every controller: cores idle during serial parts and stragglers (Amdahl) |
| Deterministic ordering; easy to reason about | Independent systems (audio mixing, AI, physics) can't overlap |
| No access declarations needed | Small controllers aren't worth parallelizing, so cores stay underused |

**Verdict:** The right *first step*, and parallel-for remains useful inside every model. It doesn't reach the "max out cores" goal by itself.

## 3.3 Option C: Static system graph (DAG) + dynamic tasks (recommended)

YAML describes systems as nodes of a dependency graph, not a strict sequence. Each system declares its **dependencies** and/or the **data it reads and writes**. The scheduler runs every system whose dependencies are satisfied, in parallel. Inside a system, tasks are spawned dynamically, and the system node completes when its task group reaches zero.

Bevy, Unity DOTS and many proprietary engines work this way.

| Pros | Cons |
|---|---|
| Independent systems overlap automatically; cores stay busy across system boundaries | Needs read/write declarations, which must be correct |
| The graph is data-driven, so it maps well onto YAML | Execution order of independent systems varies between runs (less determinism) |
| Scheduler can validate conflicts (two writers to the same data) at load time | More complex scheduler; debugging concurrency is harder |
| Dynamic bursts inside a system are still allowed | The graph has to be rebuilt or re-validated on hot reload |

## 3.4 Option D: Fully dynamic task graph with fibers

Everything is a job. Jobs can *wait* on counters in the middle of a function. The waiting job's fiber is suspended and the worker picks up another job. Naughty Dog's engine is the well-known example (Gyrling, *Parallelizing the Naughty Dog Engine Using Fibers*, GDC 2015).

| Pros | Cons |
|---|---|
| Best core utilization; code can be written in a natural sequential style ("spawn, wait, continue") | Fibers are platform-specific (context switching, stack allocation) |
| Waiting never blocks a thread | Thread-local storage and OS mutexes become unsafe across a wait (a fiber may resume on another thread) |
| Very flexible | Debuggers, profilers and sanitizers understand fibers poorly; stack sizing issues |

**Verdict:** A possible later evolution. Start with continuations and help-while-waiting (section 4.4), which cover most needs without fibers.

## 3.5 Option E: Frame pipelining

Different frames overlap. While simulation runs frame N+1, rendering runs frame N on a snapshot of the state.

| Pros | Cons |
|---|---|
| Rendering and simulation run in parallel even if each is serial internally | Adds a frame of input latency |
| Large throughput win when render submission is heavy (single GL context) | Needs a clean **extract** step that copies render data from the simulation world into a render world |
| Pairs naturally with the existing `StateUpdater` snapshot | More memory; two copies of render-relevant state |

**Verdict:** Orthogonal to options B–D and worth planning for, but not needed in the first iteration. Design the *extract* stage early so pipelining can be switched on later.

## 3.6 Comparison

| Model | Core utilization | Complexity | Determinism | Fits YAML pipeline |
|---|---|---|---|---|
| A. Thread per system | Low | Low | Medium | Partially |
| B. Fork-join in controllers | Medium | Low | High | Yes (unchanged) |
| C. System DAG + tasks | High | Medium | Medium | Yes (graph instead of list) |
| D. Fibers, dynamic | Highest | High | Low | Possible, but implicit |
| E. Frame pipelining | +Render overlap | Medium | Medium | Yes (extra stage) |

**Recommended direction:** **C**, starting with the **B** subset, keeping **A** only for affinity-bound systems, and planning **E** through an extract stage. **D** stays optional.

---

# 4. Task System Design

## 4.1 Threads

```
main thread      : OS/window events, frame orchestration; also executes tasks while waiting
worker threads   : hardware_concurrency - 1 (- dedicated threads), pinned or not
dedicated threads: render submission (if a GL context is bound), audio callback (driver-owned)
I/O threads      : 1–2, block on files/network; never run CPU tasks
background pool  : optional 1–2 threads at lower OS priority for long-running CPU work
```

**Key rule:** worker threads must never block on the OS (file reads, sleeps, waits on other processes or long locks). A blocked worker is a lost core. Blocking work belongs on I/O threads or OS async I/O. Its completion becomes an event or a task continuation.

## 4.2 Queues

| Queue | Structure | Why |
|---|---|---|
| Per-worker local queue | **Chase–Lev work-stealing deque** (owner pushes/pops at the bottom, thieves steal from the top) | Spawning and running locally is cheap; LIFO keeps caches warm; stealing balances load |
| Global injection queue | Bounded **MPMC ring** (Vyukov) | Threads that aren't workers (main, I/O, event producers) submit tasks |
| Priority levels | Separate deques/rings per priority (e.g. *critical*, *frame*, *background*) | Frame work isn't starved by background work |

Chase–Lev deques and bounded rings with preallocated, recycled storage **need no memory reclamation scheme**. Only the deque's buffer growth needs one. Use a fixed capacity with overflow into the injection queue, or retire old buffers at the frame boundary.

## 4.3 Task representation and memory

- A task is `{ fn, payload[N] (small-buffer closure), counter*, continuation*, priority, affinity }`, around one or two cache lines, with no `std::function` and no heap allocation.
- **Frame tasks are allocated from per-worker frame arenas** (linear allocators). At the frame boundary, all arenas are reset in O(1). This is the biggest simplification the frame boundary gives: **frame-scoped memory needs no EBR, no hazard pointers and no reference counting.**
- Long-running tasks are allocated from a separate pool or the general allocator, because their lifetime isn't bounded by a frame.

## 4.4 Waiting and dependencies

Three ways to express "B runs after A":

| Mechanism | Description | Trade-off |
|---|---|---|
| **Continuations** | A's counter reaching zero schedules B. No one waits. | No blocking at all; code is split into callbacks. Best for the system DAG. |
| **Help-while-waiting** | `wait(counter)` runs other tasks from the queues until the counter reaches zero | Natural code; risk of deep stacks and of picking up a task that itself waits on something that can't finish. Restrict it to sync points and to *frame* tasks only. |
| **Fibers** | Suspend the fiber and resume it when the counter reaches zero | Natural code, no stack problems; see Option D for the costs |

**Rule:** a frame task must never wait for a long-running task. That leads either to a deadlock or to the frame stalling for an unbounded time.

## 4.5 Structured task groups ("bursts")

```cpp
TaskScope scope{ frameContext };           // counter owned by the controller's stage node
scope.parallelFor(entities, chunkSize, [&](Range r){ ... });
scope.spawn([&]{ ...; scope.spawn(...); }); // nested spawn increments the same counter
// stage completes (continuation fires) when the counter reaches 0
```

- The child increments the counter **before** it is enqueued, so the count can't reach zero early.
- Nested spawns belong to the same scope, so "the whole burst is done" is a single counter check.
- The stage node completes when its scope counter reaches zero, which triggers dependent stages.

---

# 5. Task Lifetime Classes

Making the lifetime class explicit at spawn time is how "long-running tasks must not break the frame" turns into an enforceable rule instead of a convention.

| Class | Ends | May read | May write | Memory | Waited on by |
|---|---|---|---|---|---|
| **Frame task** | Before the frame boundary | Frame state, according to declared access | Frame state, according to declared access; command buffers | Frame arena | Stage / frame barrier |
| **Long-running task** | Any frame | **Owned copies or immutable snapshots only** | **Only its own data**; results go out by message | Pool / general allocator | Nobody (results via mailbox) |
| **Detached task** | Whenever | Its own payload | External sinks (log, telemetry, file) | Pool | Nobody; drained at shutdown |
| **I/O operation** | Whenever | Its request | Its result buffer | I/O pool | Completion → event/continuation |

## 5.1 Rules for long-running tasks

These formalize the intuition that long-running tasks should not touch frame state:

1. **Inputs are copied or immutable.** At spawn time the task receives a copy of what it needs, or a handle to an **immutable, versioned snapshot** (for example navmesh version 42).
2. **Outputs are messages.** Results are posted to a **mailbox** (an MPSC ring). A dedicated *integrate* stage drains it inside the frame and applies the results, as frame code running under the normal access rules.
3. **Results can be stale.** By the time a result arrives, the entity may have been destroyed or the request superseded. Use **generation-tagged handles** and request IDs so outdated results are discarded instead of applied.
4. **Cancellation is cooperative.** A cancellation token is checked between chunks. Scene unload or hot reload cancels and drains the long-running tasks that belong to it.
5. **Chunking.** Tasks can't be preempted. A long computation is split into chunks that re-enqueue themselves, so background work never holds a worker for long. Alternatively, run it on the lower-priority background pool.
6. **No EBR critical section across chunks.** A long-running task that holds an EBR guard stops the epoch from advancing. All reclamation then stops for as long as the task runs. This is EBR's main weakness (see `epochBasedReclamation.md`). Long-running tasks must protect shared data with **reference-counted snapshots** or **hazard pointers**, or enter EBR only briefly within each chunk.

## 5.2 Snapshot lifetime options for long-running tasks

| Mechanism | Fits when |
|---|---|
| Reference-counted immutable snapshot (`shared` handle) | Large, rarely changing data (navmesh, terrain, asset tables) |
| Copy into the task's own buffer | Small inputs (a path request: start, goal, agent params) |
| Hazard pointers | Fine-grained access to lock-free structures from long-lived threads |
| EBR guard per chunk | Short reads from a long task; never hold it across a re-enqueue |

---

# 6. Frame Structure, Sync Points and Memory Reclamation

## 6.1 A proposed frame

```
┌ frame begin ───────────────────────────────────────────────────────────────┐
│ 1. begin       : swap event rings, read input snapshot, start frame arena     │
│ 2. input/events: drain external events; run handlers (may spawn frame tasks)  │
│ 3. integrate   : drain long-task mailboxes; apply results                     │
│ 4. simulation  : fixed-step loop (0..N iterations); each iteration is a DAG   │
│                  of systems (scripts, AI, physics, movement, transform, …)    │
│ 5. post-sim    : state snapshot (previous/current, for interpolation)         │
│ 6. extract     : copy render-relevant data into the render world              │
│ 7. render      : culling/sorting in parallel; submission on the GL thread     │
│ 8. audio, UI, … : can run in parallel with render, depending on their access  │
├ frame boundary (all frame tasks done) ──────────────────────────────────────┤
│ 9. finalize    : apply deferred structural changes (command buffers)          │
│                  free retired objects (QSBR: two frames old)                  │
│                  reset frame arenas                                           │
│                  apply hot reload, pipeline changes, unsubscribe requests     │
└──────────────────────────────────────────────────────────────────────────────┘
```

Stages 2–8 can overlap wherever their declared access permits. The frame boundary is a hard barrier.

## 6.2 The frame boundary as a quiescent point

Because every frame task has finished at the boundary, the boundary is a **quiescent state** for all worker threads in the QSBR sense:

- Lock-free structures used only by frame tasks (handler tables, scene index structures, task-system buffers) can **retire** nodes at any time. The engine frees them after two frame boundaries. **Frame tasks need no guards at all.**
- Only the actors that *aren't* bounded by frames need explicit protection: long-running tasks, I/O threads, the audio callback, and the render thread if pipelining is on. They use hazard pointers, reference-counted snapshots, or short EBR guards. The reclaimer combines "two frames have passed" with "no non-frame guard holds an older epoch".

This is a strong reason to keep the frame/long-task split strict: it lets almost all engine code run with zero reclamation overhead.

## 6.3 Structural changes and command buffers

EnTT and most ECS libraries aren't safe for concurrent structural changes (creating or destroying entities, adding or removing components). Parallel iteration over views is safe when writers touch disjoint components.

- Frame tasks record structural changes into **per-worker command buffers** (allocated in the frame arena).
- The command buffers are applied at defined sync points: at the end of a stage, or in *finalize*.
- Long-running tasks never record into frame command buffers directly. Their results go through the mailbox, and the integrate stage records them.

---

# 7. Data Access and Race Avoidance

## 7.1 Declared access

Each system (and optionally each task type) declares what it touches:

```yaml
movement:
  controller: MovementController
  reads:  [LinearVelocity, AngularVelocity]
  writes: [Position, Rotation]
```

- The scheduler derives the DAG: systems with conflicting access are ordered, by YAML order or by explicit `after:`. Systems without conflicts run in parallel.
- **Load-time validation:** two writers of the same component with no ordering between them is a configuration error.
- **Debug-time validation:** in debug builds, wrap component storage access so it checks that the current system declared the access. This catches most errors before ThreadSanitizer would.
- C++ alternative: declare access in the controller type (`using Reads = TypeList<…>; using Writes = TypeList<…>;`). This is type-safe, but the YAML can't override it. A hybrid is possible: C++ declares access, YAML declares placement and ordering.

## 7.2 Other race-avoidance patterns

| Pattern | Use |
|---|---|
| **Double-buffered state** (previous/current) | Readers in the next frame read *previous*; writers write *current*. Already partly present (`StateUpdater`). |
| **Read-only phases** | After simulation, scene data is read-only until finalize, so extract, render, audio and UI can all read it in parallel. |
| **Partitioning** | Parallel-for over disjoint entity ranges; each task owns its range. |
| **Thread-local accumulation + reduce** | Statistics, bounding boxes, event emission: accumulate per worker, merge at a sync point. |
| **Command buffers** | Structural changes and cross-system writes (section 6.3). |
| **Message passing** | Long-running tasks, I/O, external producers. |

---

# 8. The Event System in This Architecture

## 8.1 Event categories

| Category | Producer | Delivered | Transport |
|---|---|---|---|
| **External events** (window, input, file watcher, display) | OS callbacks, I/O threads | Input/events stage of the next frame | Per-producer SPSC rings or bounded MPSC ring |
| **Frame events** (gameplay: collision, movement complete, entity died) | Frame tasks | At the next **drain point**: the end of the stage, or a later stage | Per-worker buffers in the frame arena, merged at the drain point |
| **Results** (long-running task finished, asset loaded) | Long tasks, I/O | Integrate stage | Mailbox (MPSC ring) |
| **Lifecycle notifications** (pipeline init/stop, application exit) | Main thread | Immediately (synchronous) | Direct call |

## 8.2 Where handlers run

| Option | Description | Pros | Cons |
|---|---|---|---|
| **H1. Inline at the drain point** | Drain events in order and call handlers on the draining thread | Deterministic order; simple | Serial; a heavy handler delays the stage |
| **H2. Handlers as tasks** | Each handler (or each batch of events of one type) becomes a task | Parallel | Handlers need access declarations; ordering between handlers is lost |
| **H3. Handlers bound to stages** | A subscription declares the stage it runs in (`on: simulation`) and its access, like a small system | Fits the DAG; parallel and validated | More configuration; handlers become systems |

**Suggested approach:** H1 by default, with handlers expected to be cheap. A handler that needs heavy work **spawns frame tasks** (joined by the stage's scope) or **long-running tasks** (results via mailbox), so H1's serial part stays small. Evolve to H3 for gameplay events once the system DAG exists.

## 8.3 Event rules

- Events emitted during a drain go to the **next** drain point. There is no re-entrancy during delivery, so there can be no deadlocks or unbounded recursion.
- Event payloads are **trivially copyable and fixed-size**. Large data travels as handles into a frame arena or an asset table.
- The order within one stream is preserved. Cross-type ordering is preserved by using one stream per drain point, or by a global sequence number.
- The subscriber table is a **copy-on-write snapshot**, retired through frame QSBR (section 6.2). Subscribing or unsubscribing from any thread and during dispatch is safe, and the change takes effect at the next drain.
- Subscriptions are RAII tokens tagged with their owner and library, so unloading a library first removes its handlers and then waits for a frame boundary before unmapping its code.

## 8.4 Event handlers spawning tasks

Event handlers are frame code, so they spawn work through the same API:

- `scope.spawn(...)`: a frame task, joined before the end of the stage.
- `longTasks.spawn(request, mailbox)`: a long-running task; the result comes back as a *result* event in a later frame's integrate stage.

---

# 9. YAML Configuration Sketch

```yaml
pipeline:
  workers: auto            # hardware_concurrency - reserved
  stages:
    - name: input
      affinity: main       # GLFW must poll on the main thread
      systems: [WindowSystemController, EventDispatcher]

    - name: integrate
      systems: [MailboxIntegrator]

    - name: simulation
      repeat:
        trigger: TimeFrameTrigger
        duration: { milliseconds: 33.333 }
      graph:
        scripts:      { controller: ScriptController,      reads: [ScriptState], writes: [Intent] }
        acceleration: { controller: AccelerationMovementController, reads: [Intent], writes: [LinearVelocity, AngularVelocity] }
        movement:     { controller: MovementController,    reads: [LinearVelocity, AngularVelocity], writes: [Position, Rotation] }
        transform:    { controller: TransformController,   reads: [Position, Rotation], writes: [WorldTransform] }
        physics:      { controller: PhysicsController,     after: [movement], writes: [Position, Collision] }

    - name: post-sim
      systems: [StateUpdater]

    - name: extract
      systems: [RenderExtract, AudioExtract]

    - name: present
      parallel:
        render: { controller: ViewController, affinity: render }
        audio:  { controller: AudioController }
        ui:     { controller: UiController }
```

Notes:

- `repeat` keeps the existing trigger semantics, so the fixed-step sub-graph can run 0..N times.
- `affinity` covers the systems that must run on a specific thread.
- The graph is validated at load time: cycles, conflicting writes, unknown components. On hot reload, the pipeline is rebuilt and swapped at the frame boundary.

---

# 10. Build vs. Reuse

| Option | Notes |
|---|---|
| **Custom** (planned) | Full control, and it uses the engine's allocators and lock-free structures. The most effort and the highest correctness risk. |
| **enkiTS** | Small, C/C++, task sets and pinned tasks; easy to read, a good reference. |
| **Taskflow** | Task graphs with conditional and dynamic subflows; close to Option C. |
| **oneTBB** | Mature work stealing and flow graph; heavyweight, with its own allocator. |
| **marl** (Google) | Fiber-based scheduler; a reference for Option D. |
| **Bevy ECS scheduler** (Rust) | A good reference for access-declared system graphs and extract-based render pipelining. |

Even when building a custom system, studying enkiTS (scheduler), Taskflow (graph model) and Bevy (access declarations, extract) shortens the design work considerably.

---

# 11. Determinism, Debugging and Tooling

- **Determinism.** A parallel DAG makes the order of independent systems nondeterministic. If replays or lockstep networking matter, make results order-independent: sort command buffers by entity ID before applying, merge per-worker event buffers in worker-index order, use deterministic reductions.
- **Profiling.** Instrument tasks and stages with a timeline profiler (for example Tracy, or the existing profiling service) from day one. The worker timeline is the main tool for finding idle gaps and stragglers.
- **Validation.** Debug-mode access checking (section 7.1); assertions that frame tasks don't outlive the frame; assertions that long-running tasks don't hold EBR guards.
- **Sanitizers.** Run stress tests under ThreadSanitizer and AddressSanitizer in CI.
- **A single-threaded mode.** A config switch that runs everything inline on one thread, for debugging and as the baseline that the parallel results must match.

---

# 12. Risks and Open Questions

1. **Granularity.** If tasks are too small, scheduling overhead dominates. If they're too big, load is imbalanced. Needs measurement; start with a chunk size of around 50–200 µs of work per task.
2. **How strict should declared access be?** Component-level access is coarse but simple. Archetype-level or entity-range-level access is finer but complex.
3. **Render thread and GL context.** OpenGL forces a single submission thread. Is that the main thread or a dedicated render thread? This affects windowing (main thread on macOS) and pipelining.
4. **Scripts.** Is the scripting runtime thread-safe? If not, scripts need affinity or per-thread VMs.
5. **Fixed-step loop inside a parallel DAG.** Repeating a sub-graph N times per frame is easy in the graph model, but the frame boundary moves out by N × sub-graph latency. A spiral-of-death guard is needed (cap N).
6. **Long-running tasks and hot reload.** Cancelling and draining long tasks owned by a library before unloading it needs a registry of running tasks per library.
7. **Priority inversion.** Frame-critical tasks queued behind background chunks; mitigated by priority queues and chunking.
8. **Oversubscription.** I/O threads, the audio thread, driver threads and the background pool all compete with workers for cores. Tune the number of workers to cores minus dedicated threads.

---

# 13. Incremental Roadmap

Each step delivers value on its own and doesn't need the later ones:

1. **Task system core.** Workers, Chase–Lev deques, injection ring, task counters and scopes, frame arenas. Use it for `parallelFor` inside heavy existing controllers (Option B).
2. **Frame boundary.** A barrier, frame QSBR reclamation, command buffers applied in finalize.
3. **Event system rewrite.** Rings for external events, per-worker frame event buffers, a copy-on-write subscriber table, RAII subscriptions.
4. **Long-running tasks.** Background priority or pool, mailboxes and the integrate stage, cancellation tokens, snapshot handles.
5. **System DAG from YAML.** Access declarations, load-time validation, debug access checking (Option C).
6. **Extract stage and render separation**, then optional frame pipelining (Option E).
7. **Optional:** fibers (Option D) if continuations and help-while-waiting turn out to be limiting.

---

# 14. Summary

- Model the frame as a **validated DAG of systems** configured in YAML. Systems spawn **structured bursts of frame tasks** onto a **work-stealing task system**.
- The **frame boundary** is a hard barrier and a natural quiescent point. That lets almost all engine code use lock-free structures **without reclamation guards**, and frame memory be reset in bulk.
- **Long-running tasks** are isolated: they work on copies or immutable snapshots, never hold EBR guards across chunks, and return results through mailboxes integrated inside the frame.
- **Events** fit the same model: external events go through reclamation-free rings, frame events through per-worker buffers merged at drain points, results through mailboxes. Handlers are cheap and spawn tasks for heavy work.
- Begin with fork-join inside existing controllers, and grow toward the DAG, extract/pipelining and possibly fibers in measured steps.
