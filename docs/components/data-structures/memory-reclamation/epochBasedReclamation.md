# Epoch-Based Reclamation (EBR)

This document describes **Epoch-Based Reclamation** in general terms: the problem it solves, how it works, how to implement it, and where it fits in a game engine. The first part is a theory reference that does not depend on a specific implementation. The section [Implementation in Dory](#implementation-in-dory) maps the theory to the engine's code.

The companion document [Hazard Pointers](hazardPointers.md) describes the other reclamation scheme implemented in Dory, and both documents follow the same structure.

---

## The Problem

In a lock-free data structure, a thread can remove a node while other threads are still reading it:

```
Thread A                          Thread B
--------                          --------
node = head.load()
                                  head.CAS(node, node->next)   // node unlinked
                                  free(node)                   // memory released
value = node->value               // use-after-free
```

With locks, the remover knows that nobody else is inside the structure. Without locks, it doesn't. So it cannot tell whether freeing the node is safe.

The remover therefore has to **defer** the free until it can prove that no thread still holds a reference. Every safe memory reclamation (SMR) scheme comes down to proving this:

```
No thread that could have seen the node is still running code that might touch it.
```

Schemes differ in how they establish that proof:

| Scheme | What readers publish | What the reclaimer checks |
|---|---|---|
| Hazard pointers | Each pointer they are about to use | Whether the node's address is in any hazard slot |
| Reference counting | An increment per access | Whether the count is zero |
| **Epoch-based reclamation** | **Only that they are inside a critical section, and in which epoch** | **Whether every thread has passed a grace period** |

EBR doesn't track individual pointers. It tracks **time**.

---

## Core Idea

EBR is built on one observation:

```
If a node was unlinked at time T, only threads that were already inside a critical
section at time T can still hold a reference to it.
```

A thread that enters a critical section after the node was unlinked can't reach it, because it's no longer in the structure. So the reclaimer doesn't need to know *what* each thread reads. It only needs to wait until every thread that was active at time T has **left its critical section at least once**. That wait is called a **grace period**.

EBR measures grace periods with a coarse logical clock called the **epoch**:

- There is one **global epoch** counter.
- Each thread, on entering a critical section, **announces** the global epoch it observed.
- The global epoch may advance from `e` to `e + 1` only when **every active thread has announced `e`**.
- A node retired during epoch `e` may be freed once the global epoch reaches **`e + 2`**.

---

## Terminology

| Term | Meaning |
|---|---|
| **Global epoch** | Shared monotonically increasing counter |
| **Local epoch** | The epoch a thread announced when it last entered a critical section |
| **Critical section** (also *pinned*, *read-side section*) | A region in which the thread may dereference shared nodes |
| **Active / quiescent** | Whether a thread is currently inside a critical section |
| **Retire** | Hand a removed node to the reclamation system instead of freeing it |
| **Limbo list** (also *retire list*) | Retired nodes that are waiting for their grace period |
| **Grace period** | An interval after which no pre-existing reader can still hold a reference |

---

## Why Two Epochs

Assume a node is retired while the global epoch is `e`. Which threads could still hold it?

- Threads that were active with local epoch `e`.
- Threads that were active with local epoch `e - 1`. The epoch advanced to `e` while they were still inside: an advance only requires them to have *announced* the old value, not to have left.

No thread can be active with a local epoch of `e - 2` or older. The advance from `e - 1` to `e` required every active thread to announce `e - 1`.

Now follow the global epoch forward:

```
global = e      node retired; readers may be in epoch e-1 or e
global = e + 1  advance required all active threads at e    → e-1 readers have left
global = e + 2  advance required all active threads at e+1  → e readers have left
```

At `e + 2`, every thread that could have seen the node has left its critical section. Any thread active now entered after the unlink and can't reach the node. The node is safe to free.

```
safe(node)  ⇔  globalEpoch - node.retireEpoch ≥ 2
```

Because a node waits at most two advances, an implementation only ever needs **three** limbo generations: current, previous, and safe. That gives the classic "three bucket" layout, where buckets are indexed by `epoch mod 3`.

---

## The Algorithm

### State

```
global_epoch : atomic<u64>                 // starts at some value, e.g. 0 or 1

per thread t:
    local_epoch[t] : atomic<u64>
    active[t]      : atomic<bool>          // often packed into local_epoch as a bit
    limbo[t]       : list of (ptr, deleter, retire_epoch)
```

### Enter critical section

```
enter(t):
    e = global_epoch.load()
    local_epoch[t].store(e)
    active[t].store(true)
    full_fence()                           // store → load barrier, see "Memory Ordering"
```

After `enter`, the thread may load and dereference shared pointers.

### Leave critical section

```
leave(t):
    active[t].store(false, release)
```

The release makes sure all reads inside the section happen before the thread looks quiescent.

### Retire

```
retire(t, ptr, deleter):
    // ptr must already be unlinked: no new reader can reach it
    e = global_epoch.load()
    limbo[t].push(ptr, deleter, e)

    if limbo[t].size() exceeds threshold:
        try_advance()
        collect(t)
```

### Try to advance the epoch

```
try_advance():
    e = global_epoch.load()
    full_fence()
    for each thread i:
        if active[i] and local_epoch[i] != e:
            return false                   // someone still lags behind
    return global_epoch.CAS(e, e + 1)
```

The condition is **`local != e`**, not `local <= e`. A thread that has already announced the current epoch doesn't block the advance. Requiring every active thread to be quiescent would be a much stronger condition. Threads that stay inside critical sections most of the time would then starve reclamation.

### Collect

```
collect(t):
    g = global_epoch.load()
    for node in limbo[t]:
        if g - node.retire_epoch >= 2:     // unsigned subtraction, safe across wrap-around
            node.deleter(node.ptr)
            remove node from limbo[t]
```

### Example: lock-free stack pop

```
pop(t):
    enter(t)
    loop:
        node = head.load(acquire)
        if node == null:
            leave(t); return none
        next = node->next                  // safe: we are inside a critical section
        if head.CAS(node, next):
            break
    value = move(node->value)
    leave(t)
    retire(t, node, delete_node)
    return value
```

The node is retired after `leave`. That is safe because the node is already unlinked, so no new reader can reach it. Retiring inside the critical section is just as correct.

Compare this with hazard pointers: there's no per-pointer publish and no re-validation loop. One enter/leave pair protects every pointer the operation touches.

---

## Memory Ordering

EBR is simple at the algorithm level, but it is easy to get wrong at the memory model level. The critical pattern is a **store followed by a load**, on two sides:

```
Reader (enter)                       Reclaimer (try_advance)
--------------                       -----------------------
store local_epoch / active           store global_epoch (CAS)
load  shared pointers                load  every thread's active / local_epoch
```

Acquire/release doesn't order a store before a later load, even on x86. Without a full barrier, the reclaimer can read a stale "inactive" flag while the reader already reads a pointer the reclaimer is about to free.

Rules of thumb:

- Put a **`seq_cst` fence** (or use `seq_cst` operations) **after announcing** in `enter`.
- Put a **`seq_cst` fence before scanning** thread states in `try_advance`, and do the epoch CAS with at least `acq_rel`.
- `leave` only needs **release**.
- `retire` must read the epoch **after** the unlink is globally visible. A `seq_cst` load, or a fence after the unlinking CAS, guarantees that.

The `enter` fence is the main per-operation cost of EBR. Some implementations reduce it:

- **Batch operations:** amortize one `enter`/`leave` over many accesses.
- **Asymmetric fences:** OS-assisted barriers such as `membarrier` on Linux or `FlushProcessWriteBuffers` on Windows move the heavy fence to the rare reclaimer side and leave readers with a compiler-only barrier.

---

## Implementation Considerations

### Thread registration

Every participating thread needs a state slot. The options are:

- **Fixed thread indices.** Allocate `MaxThreads` slots up front and give each thread an index. This is simple, deterministic, and has no allocation. It fits engines where worker threads are created at startup.
- **Dynamic registration.** Keep a lock-free list of thread records claimed on first use and released on thread exit. This is more flexible but needs its own reclamation for the records.

Pad every per-thread record to a **cache line** to avoid false sharing.

### Nesting

Operations often call each other: a queue operation might call into an allocator that also uses EBR. If `leave` simply clears the active flag, an inner section ends the outer one too early. Use a **per-thread nesting counter**:

```
enter: if (nesting++ == 0) announce epoch
leave: if (--nesting == 0) mark inactive
```

### Limbo list storage

- **Per-thread lists** avoid contention. Only the owning thread pushes and collects.
- **Three buckets per thread** (indexed by `epoch mod 3`) allow freeing a whole bucket at once instead of checking each node.
- **Fixed-capacity arrays** give deterministic memory. Decide in advance what happens on overflow: force an advance and collect, fall back to a slow path, or assert in debug builds.
- **Orphaned nodes.** When a thread exits with nodes still in limbo, hand them to a global list so another thread can free them later.

### When to advance and collect

Advancing too often means more scans of all thread states. Advancing too rarely means more memory in limbo. Common policies:

- Every N retirements, which is the classic approach.
- When limbo reaches a size or byte threshold.
- At a natural synchronization point, such as the end of a frame or job batch.
- From a dedicated background reclaimer thread.

### Shutdown

To free everything at teardown, all threads must be quiescent. Then advance the epoch at least twice, or simply free every limbo list without age checks, since no reader can exist.

### Type-erased deletion

Limbo lists usually store `(void* ptr, deleter)` pairs, so one list can hold nodes of different types and allocators. The deleter can be a function pointer, a small interface object, or a custom allocator's free routine.

---

## Strengths and Weaknesses

### Strengths

- **Cheap reads.** One announce per operation, not per pointer. Traversing long structures such as lists, trees, or hash chains costs the same as touching one node.
- **Simple data structure code.** Readers don't need protect/validate loops and don't have to reason about which pointers to protect.
- **Batching.** Reclamation happens in bulk, which suits pool and arena allocators.
- **High throughput** in read-heavy workloads. EBR is usually among the fastest SMR schemes.

### Weaknesses

- **Not robust.** One thread that stalls inside a critical section (preempted, blocked on I/O, stuck in a long loop) stops the epoch from advancing. **All** reclamation stops, and memory grows without bound.
- **Unbounded memory in theory.** The amount in limbo depends on scheduling, not on the structure's size.
- **Coarse.** A long critical section delays the freeing of every node retired anywhere, not only the nodes it touches.
- **Requires discipline.** Pointers must never escape a critical section. Holding a node pointer after `leave` is a use-after-free.

### Comparison with hazard pointers

See [Hazard Pointers](hazardPointers.md) for the full description.

| Property | EBR | Hazard pointers |
|---|---|---|
| Read-side cost | One fence per critical section | One fence per protected pointer |
| Long traversals | Cheap | Expensive (protect each step) |
| Memory bound | Unbounded if a thread stalls | Bounded: `threads × slots + retired` |
| Stalled thread impact | Blocks all reclamation | Blocks only the nodes it protects |
| Code complexity in containers | Low | Higher (protect/validate loops) |
| Reclamation cost | Scan thread states, free in batches | Snapshot hazards, search per node |

---

## Variants

- **Quiescent-State-Based Reclamation (QSBR).** Threads don't mark entry and exit. Instead they periodically declare a **quiescent state** ("I hold no references right now"). The read side costs nothing, but every thread must report regularly. It is a natural fit for loops with a well-defined idle point, such as a frame boundary. This is the model behind Linux kernel RCU.
- **DEBRA / neutralization-based EBR.** Adds a mechanism, such as signals, to force stalled threads out of their critical sections, which restores robustness.
- **Hazard eras / interval-based reclamation (IBR).** Hybrids that tag nodes with birth and retire epochs, with readers publishing epochs instead of pointers. They keep most of EBR's speed while bounding memory when threads stall.
- **Read-Copy-Update (RCU).** A usage pattern more than an algorithm: readers access a shared snapshot, writers publish a modified copy and retire the old one. EBR or QSBR provides the grace periods.

---

## Use Cases in a Game Engine

A game engine is a natural fit for EBR. Its work is organized into **frames**, so it already has a natural epoch boundary, and many of its shared structures are **read constantly and changed rarely**.

### Frame-based reclamation

The game loop already has points where no worker holds references from the previous frame: the end of the frame, after the job system has drained. Advancing the epoch there turns EBR into **QSBR with frames as quiescent states**:

```
frame N:    systems read shared data, retire removed objects (tagged N)
end of N:   all jobs done → advance epoch
frame N+2:  objects retired in frame N are freed
```

This makes reclamation predictable. Memory is freed at fixed points, often in one batch, and it costs almost nothing on the read side.

### Lock-free job and task systems

Work-stealing deques, MPMC job queues, and dependency counters create and destroy many small nodes per frame. With EBR, workers enter around each job pop or steal, and node memory goes back to a pool once a frame boundary or grace period has passed.

### Read-mostly registries (RCU style)

Many engine tables are read every frame by many threads but updated rarely:

- component and type registries
- asset handle → resource tables
- input bindings, configuration, and console variables
- material/shader permutation caches
- string interning tables

With RCU over EBR, readers access the current table without locks. A writer builds a new version, swaps a pointer atomically, and retires the old version. Readers never block, and old versions disappear once readers have moved on.

### Asset streaming and hot reload

When a texture, mesh, script, or shader is reloaded, systems on other threads may still hold the old version for the current frame. The loader publishes the new resource and **retires** the old one. EBR makes sure the old resource is destroyed only after every frame that could have used it has finished. GPU resources need an additional fence, because the GPU runs several frames behind. A common pattern combines EBR with a GPU frame fence counter: free when both the CPU epoch and the GPU fence have passed.

### Game thread / render thread handoff

The simulation produces render snapshots or command lists that the render thread consumes one or two frames later. Snapshot buffers can be retired by the producer and freed once the consumer has advanced its epoch. This replaces hand-written double or triple buffering logic.

### Scene and spatial structures

Concurrent scene graphs, spatial hash grids, BVHs, and ECS archetype tables are traversed by many systems in parallel: physics, culling, AI queries, audio occlusion. When entities are destroyed or structures rebuilt, the removed nodes, chunks, or tables are retired, not freed. Long traversals are where EBR beats hazard pointers most clearly.

### Event and message systems

Lock-free event queues and subscriber lists, where listeners can register and unregister while events are dispatched, can retire removed subscriber nodes and consumed event blocks.

### Where EBR is a poor fit in an engine

- **Long-lived or blocking threads.** File I/O, network, or audio threads that block inside a critical section stop reclamation for everyone. Keep critical sections short, never block inside one, or give such threads [hazard pointers](hazardPointers.md) instead.
- **Strict memory budgets** (consoles, mobile). A stall during a loading hitch can grow limbo lists quickly. Use fixed-capacity limbo storage with a defined overflow policy, and watch limbo size in debug builds.
- **Objects that must be destroyed deterministically right away**, for example ones that release external handles or have gameplay-visible side effects. Prefer explicit ownership or reference counting for these.

---

## Implementation in Dory

The implementation lives in `components/data-structures/include/dory/data-structures/memory-reclamation/`. EBR and hazard pointers share one generic interface, so containers are written once against "a domain" and work with either scheme.

| File | Contents |
|---|---|
| `epochBasedReclamation.h` | `EpochBasedDomain`, `EpochBasedDomainTraits`, `ThreadEpochState`, `EpochRetiredNode` |
| `domain.h` | `MemoryReclamationDomain`, the CRTP base shared by both schemes |
| `guard.h` | `Guard`, the move-only RAII handle shared by both schemes |
| `retireList.h` | `RetiredNode`, `RetireList` (fixed-capacity array with in-place compaction) |
| `janitor.h` | `Janitor` (type-erased deleter) and `ObjectJanitor<T, TAllocator>` |

### Configuration

```cpp
using Domain = EpochBasedDomain<EpochBasedDomainTraits<
    MaxThreads,                // fixed thread indices: [0, MaxThreads)
    MaxRetiredPerThread,       // capacity of each limbo list
    BlockAllocator>>;          // a GeneralAllocator for overflow blocks

BlockAllocator blockAllocator;
Domain domain(blockAllocator);
```

In normal operation all memory is inside the domain object: a cache-line-aligned global epoch that starts at 1, `MaxThreads` cache-line-aligned `ThreadEpochState {localEpoch, active}` records, and `MaxThreads` limbo lists. Each limbo list is a single array whose nodes carry their retire epoch, not three buckets.

### Overflow blocks

When a thread stalls inside a critical section, the epoch can't advance and limbo lists fill up. A full list is then **sealed**: its contents are copied into a `RetireBlock`, the block is tagged with the current global epoch, and it is appended to a per-thread list ordered by that epoch. `collect` frees whole blocks from the oldest end, with one age check per block. So `retire` never drops a node and never blocks, and memory grows only while a thread stalls, with no limit, as EBR requires.

- Blocks come from the block allocator passed to the constructor. Each holds one full limbo list (`MaxRetiredPerThread` nodes).
- Emptied blocks are kept per thread for reuse (`maxCachedBlocksPerThread`, 2), and the rest go back to the allocator. Each thread only touches its own blocks, so the overflow path has no atomics.
- `getMaxSealedBlockCount()` reports the largest number of blocks any thread held at once. Use it to size `MaxRetiredPerThread` and to spot stalled threads.

### Mapping of the algorithm to the API

| Algorithm step | Dory API |
|---|---|
| Enter | `domain.makeGuard(threadId)`: the `Guard` constructor calls `enter` |
| Leave | The `Guard` destructor calls `leave` |
| Read a shared pointer | `T* guard.protectPointer(const std::atomic<T*>& src)`: a plain acquire load for EBR |
| Retire | `domain.retire(threadId, ptr, &janitor)`: tags the node with the current global epoch |
| Try to advance | `domain.tryAdvanceEpoch()` |
| Collect | `domain.collect(threadId)`: frees nodes with `global - retireEpoch >= 2` (unsigned, safe across wrap-around) |
| Maintenance | Every 8 retires, `retire` calls `tryAdvanceEpoch()` and then `collect` |
| Collect all threads | `domain.collectAll()`, and `drain()` in the domain destructor |

`guard.reset()` and `guard.publishPointer(T* ptr)` are no-ops for EBR. They exist so that container code can be shared with hazard pointers.

### Example

`TreiberStack` (`containers/lockfree/stack.h`) is written against the generic domain interface. With `EpochBasedDomain`, its `pop` holds a guard for the whole operation, reads `_head` with `protectPointer(_head)`, and retires the popped node while the guard is still alive. See the [Hazard Pointers](hazardPointers.md#example) document for the code.

### Usage rules

- Each thread must use its own, unique `threadId` in `[0, MaxThreads)`.
- Never keep a node pointer after the guard was destroyed.
- Don't nest guards on the same thread. There is no nesting counter, so the inner guard's destructor ends the outer critical section too.
- Retire a node only after it has been unlinked from the structure.
- `collectAll()` reads other threads' limbo lists, so it is only safe when those threads aren't retiring at the same time, for example at shutdown.
- The `Janitor` passed to `retire` must outlive the domain's last collect, which includes the domain destructor.
- The block allocator must outlive the domain.

### Current gaps

The implementation differs from the description above in a few places:

- **Allocation failure.** If the block allocator returns null, `retire` drops the node and raises a release assert.
- **No nesting counter and no orphan handling.** See [Nesting](#nesting) and [Limbo list storage](#limbo-list-storage).

---

## Summary

- EBR delays freeing a removed node until every thread has passed through a quiescent point, which takes two epoch advances.
- Readers pay one announcement per operation, not per pointer, so EBR is cheap and simple for traversal-heavy, read-mostly structures.
- The cost is robustness: a stalled reader stops all reclamation.
- A frame-driven game engine is well suited to EBR, because frames provide natural epochs and quiescent points.

---

## Further Reading

- K. Fraser, *Practical Lock-Freedom*, PhD thesis, University of Cambridge, 2004. The original description of EBR.
- T. Hart, P. McKenney, A. Demke Brown, J. Walpole, *Performance of Memory Reclamation for Lockless Synchronization*, JPDC 2007. Compares EBR, QSBR, and hazard pointers.
- T. Brown, *Reclaiming Memory for Lock-Free Data Structures: There Has to Be a Better Way*, PODC 2015. DEBRA.
- P. Ramalhete, A. Correia, *Brief Announcement: Hazard Eras*, SPAA 2017.
- H. Wen et al., *Interval-Based Memory Reclamation*, PPoPP 2018.
- `crossbeam-epoch` (Rust): a widely used production EBR implementation.
