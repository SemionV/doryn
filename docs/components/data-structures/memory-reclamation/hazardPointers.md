# Hazard Pointers

This document describes **hazard pointers**: the problem they solve, how they work, how to implement them, and where they fit in a game engine. The first part is a theory reference that does not depend on a specific implementation. The section [Implementation in Dory](#implementation-in-dory) maps the theory to the engine's code.

The companion document [Epoch-Based Reclamation](epochBasedReclamation.md) describes the other reclamation scheme implemented in Dory, and both documents follow the same structure.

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
| **Hazard pointers** | **Each pointer they are about to use** | **Whether the node's address is in any hazard slot** |
| Reference counting | An increment per access | Whether the count is zero |
| Epoch-based reclamation | Only that they are inside a critical section, and in which epoch | Whether every thread has passed a grace period |

Hazard pointers track individual **pointers**, not time.

---

## Core Idea

Hazard pointers are built on one observation:

```
A reclaimer can safely free a removed node if no thread has announced
that it is using that node.
```

Each thread owns a few shared, single-writer slots called **hazard pointers**. Before a thread dereferences a node it loaded from shared memory, it writes the node's address into one of its slots. The slot says: "I may be using this node; don't free it."

A thread that removes a node doesn't free it. It **retires** the node into a private list. From time to time it **scans** all hazard slots and frees every retired node whose address is not in any slot.

There is one catch. Between loading a pointer and publishing it, the node could already have been removed and freed. Publishing is therefore always followed by **validation**: the reader re-reads the source and checks that it still points to the same node. If it does, the node was still reachable when the hazard became visible, and no reclaimer can free it any more.

```
loop:
    p = src.load()
    hazard = p
until src.load() == p          // validated: p is protected
```

---

## Terminology

| Term | Meaning |
|---|---|
| **Hazard pointer** (also *hazard slot*) | A shared, single-writer pointer slot owned by one thread |
| **Protect** | Publish a pointer in a hazard slot and validate it |
| **Validate** | Re-read the source after publishing to confirm that the node is still reachable |
| **Clear** (also *reset*, *release*) | Set the hazard slot back to null when the pointer is no longer used |
| **Retire** | Hand a removed node to the reclamation system instead of freeing it |
| **Retire list** | Retired nodes that are waiting for a scan, private to each thread |
| **Scan** | Collect all hazard slots and free retired nodes that are not in them |
| **H** | Total number of hazard slots: `threads × slots per thread` |
| **R** | Retire list size at which a scan is triggered |

---

## Why Validation Works

Take a reader that protects node `N` loaded from `src`, and a reclaimer that removes `N` and later scans. Each side does a **store followed by a load**:

```
Reader                               Reclaimer
------                               ---------
1. hazard.store(N)                   a. src.CAS(N, N->next)   // unlink N
2. src.load() == N ?                 b. retire(N)
                                     c. scan: hazard.load()
```

With sequentially consistent ordering (see [Memory Ordering](#memory-ordering)), these operations happen in one global order. Either step 1 comes before step c, or step a comes before step 2:

- **Step 1 before step c.** The scan sees `N` in the hazard slot and keeps the node.
- **Step a before step 2.** The validation load no longer returns `N`. The reader doesn't use `N`; it retries with the new value.

Neither case lets the reader use a node that the scan doesn't see. So:

```
safe(node)  ⇔  node is retired  ∧  node ∉ HazardSet at scan time
```

Only retired nodes are freed, and a node is retired only after it is unlinked. A thread that protects a node after it has been unlinked always fails validation, so a scan never needs to wait for future readers.

### Validating interior pointers

For a single root pointer such as a stack head, "`src` still points to `N`" means "`N` is still in the structure". Deeper inside a structure, that isn't automatically true. When the reader protects `cur->next`, the node `cur` itself could have been removed in the meantime, and then its `next` field is no longer part of the structure.

So interior pointers need a stronger validation. The source must itself be protected and still reachable. Algorithms such as the Harris-Michael linked list achieve this by marking the `next` pointer of a removed node, so that a reader can detect a removed predecessor and restart.

### Protection also prevents ABA

The ABA problem happens when a node is freed, its memory is reused for a new node at the same address, and a `CAS` that expects the old node succeeds by mistake. A protected node can't be freed, so its address can't be reused while the hazard is held. A `CAS` whose expected value is protected therefore can't suffer ABA caused by memory reuse.

---

## The Algorithm

### State

```
hazard[H] : atomic<pointer>                // shared; slot k is written only by its owner

per thread t:
    retired[t] : list of (ptr, deleter)
```

Slots usually belong to threads in fixed groups: thread `t` owns slots `t × K ... t × K + K - 1`, where `K` is the number of slots per thread.

### Protect

```
protect(slot, src):
    p = src.load()
    loop:
        hazard[slot].store(p)
        full_fence()                       // store → load barrier, see "Memory Ordering"
        q = src.load()
        if q == p:
            return p                       // p is protected
        p = q
```

After `protect` returns, the thread may dereference `p` until it clears the slot.

### Clear

```
clear(slot):
    hazard[slot].store(null, release)
```

The release makes sure all reads of the node happen before the slot looks empty.

### Retire

```
retire(t, ptr, deleter):
    // ptr must already be unlinked: no new reader can protect it successfully
    retired[t].push(ptr, deleter)

    if retired[t].size() >= R:
        scan(t)
```

### Scan

```
scan(t):
    full_fence()
    snapshot = { hazard[i].load() for all i, if not null }
    sort(snapshot)                         // or insert into a hash set

    for node in retired[t]:
        if node.ptr not in snapshot:
            node.deleter(node.ptr)
            remove node from retired[t]
```

### Example: lock-free stack pop

```
pop(t):
    loop:
        node = protect(slot, head)
        if node == null:
            clear(slot); return none
        next = node->next                  // safe: node is protected
        if head.CAS(node, next):
            break
    value = move(node->value)
    clear(slot)
    retire(t, node, delete_node)
    return value
```

Compare this with EBR: every pointer the operation dereferences must be protected and validated separately. A stack pop touches only one node, so the difference is small. A traversal of a long list pays the protect cost at every step.

---

## Memory Ordering

As shown in [Why Validation Works](#why-validation-works), the correctness of hazard pointers depends on a **store followed by a load** on both sides:

```
Reader (protect)                     Reclaimer (scan)
----------------                     ----------------
store hazard[slot]                   unlink (CAS on src)
load  src (validate)                 load  every hazard slot
```

Acquire/release doesn't order a store before a later load, even on x86. Without a full barrier, the reader's validation can read `src` before its hazard store is visible. At the same time, the scan can miss the hazard and free the node.

Rules of thumb:

- Put a **`seq_cst` fence** (or use `seq_cst` operations) **between publishing the hazard and the validation load** in `protect`.
- Put a **`seq_cst` fence before reading the hazard slots** in `scan`.
- `clear` only needs **release**, and loading hazards during a scan needs **acquire**.

The `protect` fence is the main per-pointer cost of hazard pointers. It is paid at every protect, so it matters much more than for EBR, which pays once per critical section. Some implementations reduce it:

- **Asymmetric fences.** OS-assisted barriers such as `membarrier` on Linux or `FlushProcessWriteBuffers` on Windows move the heavy fence to the rare scanner side and leave readers with a compiler-only barrier. Folly's hazard pointers and the C++26 `std::hazard_pointer` rely on this.
- **Fewer protects.** Protect only what must be dereferenced, and reuse a slot that already protects the right node.

---

## Implementation Considerations

### Thread registration

Every participating thread needs its own hazard slots and retire list. The options are:

- **Fixed thread indices.** Allocate `MaxThreads × K` slots up front and give each thread an index. This is simple, deterministic, and has no allocation. It fits engines where worker threads are created at startup.
- **Dynamic registration.** Keep a lock-free list of hazard records claimed on first use and released on thread exit. This is more flexible. A scan must walk the whole list, including records that are currently unused.

Pad every hazard slot or per-thread slot group to a **cache line**, so that a thread writing its own slot doesn't invalidate the lines of other threads.

### How many slots per thread

An operation needs as many slots as pointers it must hold **at the same time**:

| Data structure | Typical slots |
|---|---|
| Treiber stack | 1 (`head`) |
| Michael-Scott queue | 2 (`head` or `tail`, plus `next`) |
| Harris-Michael linked list | 3 (`prev`, `cur`, `next`) |
| Skip lists, trees | grows with depth or levels |

Traversals use **hand-over-hand protection**: protect `next` in a free slot while `cur` is still protected, then release `cur`'s slot and swap roles. Each slot belongs to exactly one live use. Two guards that share a slot silently clear each other's protection.

### Retire list storage and scan threshold

- **Per-thread lists** avoid contention. Only the owning thread pushes and scans.
- **Scan threshold.** Michael's analysis uses `R = H + Ω(H)`, for example `R = 2H`. At most `H` retired nodes can be protected, so each scan frees at least `R - H` nodes, and the scan cost of `O(H)` per scan is amortized to **constant time per retired node**. A threshold smaller than `H` can make scans free almost nothing.
- **Fixed-capacity arrays** give deterministic memory. Decide in advance what happens on overflow: scan and retry, fall back to a slow path, or assert in debug builds.
- **Orphaned nodes.** When a thread exits with nodes still in its retire list, hand them to a global list so another thread can scan and free them later.

### Hazard snapshot lookup

A scan checks each retired node against all hazards. Common choices:

| Lookup | Cost per scan |
|---|---|
| Linear search | `O(R × H)`; only fine for very small `H` |
| Sorted array + binary search | `O(H log H + R log H)` |
| Hash set | `O(H + R)` expected |

The snapshot can live in a fixed buffer of size `H`, so the scan needs no allocation.

### Shutdown

To free everything at teardown, all threads must have cleared their hazards. Then scan every retire list once, or simply free every retired node without a check, since no reader can exist.

### Type-erased deletion

Retire lists usually store `(void* ptr, deleter)` pairs, so one list can hold nodes of different types and allocators. The deleter can be a function pointer, a small interface object, or a custom allocator's free routine.

---

## Strengths and Weaknesses

### Strengths

- **Robust.** A thread that stalls, even forever, blocks the reclamation of at most the `K` nodes in its own slots. Everything else is still freed.
- **Bounded memory.** At most `H` retired nodes can be protected at any time. With a scan threshold `R`, the number of unreclaimed nodes is bounded by about `threads × R`, independent of scheduling.
- **Precise.** A protected node delays only its own reclamation, not the reclamation of unrelated nodes.
- **Long-lived references.** A thread may hold a protected pointer for as long as it needs, without stopping reclamation for everyone else.
- **ABA protection.** A protected node can't be reused at the same address while the hazard is held.

### Weaknesses

- **Expensive reads.** Every protected pointer costs a store, a full fence and a validation load. Long traversals pay this at every step.
- **Validation retries.** Under high contention, the validation load fails often and the reader repeats the protect loop.
- **More complex data structure code.** Every dereference needs a protect, interior pointers need careful validation, and the number of slots must be planned per operation.
- **Scan cost.** Each scan reads all `H` hazard slots, which is expensive with many threads, and touches cache lines that other threads write.

### Comparison with epoch-based reclamation

| Property | Hazard pointers | EBR |
|---|---|---|
| Read-side cost | One fence per protected pointer | One fence per critical section |
| Long traversals | Expensive (protect each step) | Cheap |
| Memory bound | Bounded: `threads × slots + retired` | Unbounded if a thread stalls |
| Stalled thread impact | Blocks only the nodes it protects | Blocks all reclamation |
| Code complexity in containers | Higher (protect/validate loops) | Low |
| Reclamation cost | Snapshot hazards, search per node | Scan thread states, free in batches |

---

## Variants

- **Pass the Buck / Repeat Offender Problem (ROP).** Developed independently at the same time. Instead of waiting for a later scan, a reclaimer hands protected nodes over to the thread that protects them.
- **Hazard eras and interval-based reclamation (IBR).** Hybrids that tag nodes with birth and retire epochs, with readers publishing epochs instead of pointers. They keep most of EBR's speed while keeping a memory bound when threads stall.
- **Hazard pointers with asymmetric fences.** Production implementations, such as Folly's `hazptr` and the C++26 `std::hazard_pointer` (P2530), use asymmetric fences to make protect almost as cheap as a plain load.
- **Hazard pointers combined with reference counting.** Hazard pointers protect the short window between loading a pointer and incrementing its count. This is used for lock-free shared pointers such as `atomic<shared_ptr>` implementations.

---

## Use Cases in a Game Engine

Hazard pointers fit the parts of an engine where **robustness and bounded memory** matter more than traversal speed, and where operations touch only a few nodes.

### Short operations on queues, stacks and free lists

Job queues, MPMC message queues, and lock-free free lists of pools touch one or two nodes per operation. The protect cost is close to EBR's enter cost there, and hazard pointers add a guaranteed memory bound.

### Threads that may block

File I/O, network, audio and asset streaming threads can block on the OS or get preempted for a long time. With EBR, one such thread inside a critical section stops reclamation for the whole engine. With hazard pointers, it only keeps the few nodes it protects.

### Strict memory budgets

On consoles and mobile, memory spikes during loading hitches are costly. Hazard pointers keep the number of unreclaimed nodes bounded no matter how threads are scheduled.

### Holding a single object for a long time

Some systems hold a reference to one shared object for a long time: a streaming job reading the current version of an asset, or a tool thread inspecting a live configuration. A hazard pointer pins exactly that object while the rest of the engine keeps reclaiming normally.

### Atomic "current version" pointers

A shared pointer to the current version of an object, such as a configuration, a navigation mesh or a lookup table, can be swapped atomically by a writer. Readers protect the current version with one slot. The writer retires the old version, which is freed after the last reader clears its slot.

### Mixing both schemes

An engine doesn't have to choose one scheme globally. A common split is:

- **EBR** for worker threads in the frame-driven job system, and for traversal-heavy, read-mostly structures.
- **Hazard pointers** for blocking or long-lived threads, and for structures with strict memory budgets.

### Where hazard pointers are a poor fit in an engine

- **Long traversals.** Scene graphs, BVHs, spatial hash chains and ECS tables traversed every frame pay a fence per node. EBR is much cheaper there.
- **Many simultaneous references.** Algorithms that keep many nodes in use at once, such as tree rebalancing, need many slots per thread and grow the scan cost.
- **Batch reclamation.** EBR frees whole generations at once, which suits frame and arena allocators. Hazard pointers free whatever is unprotected at scan time.

---

## Implementation in Dory

The implementation lives in `components/data-structures/include/dory/data-structures/memory-reclamation/`. Hazard pointers and EBR share one generic interface, so containers are written once against "a domain" and work with either scheme.

| File | Contents |
|---|---|
| `hazardPointers.h` | `HazardPointersDomain`, `HazardPointersDomainTraits`, `HazardSlot` |
| `domain.h` | `MemoryReclamationDomain`, the CRTP base shared by both schemes |
| `guard.h` | `Guard`, the move-only RAII handle shared by both schemes |
| `retireList.h` | `RetiredNode`, `RetireList` (fixed-capacity array with in-place compaction) |
| `janitor.h` | `Janitor` (type-erased deleter) and `ObjectJanitor<T, TAllocator>` |

### Configuration

```cpp
using Domain = HazardPointersDomain<HazardPointersDomainTraits<
    MaxThreads,                // fixed thread indices: [0, MaxThreads)
    PointerSlotsPerThread,     // K
    MaxRetiredPerThread>>;     // capacity of each retire list
```

All memory is allocated inside the domain object: `MaxThreads × PointerSlotsPerThread` cache-line-aligned `HazardSlot`s and `MaxThreads` retire lists.

`HazardPointersDomainTraits` has a `static_assert` that `MaxRetiredPerThread > MaxThreads × PointerSlotsPerThread`. At most that many nodes can be protected at once, so a scan always makes room and a retire list can't overflow. Unlike EBR, hazard pointers therefore need no overflow blocks.

### Mapping of the algorithm to the API

| Algorithm step | Dory API |
|---|---|
| Take a slot | `domain.makeGuard(threadId, pointerToken)` returns a `Guard` for slot `threadId × K + pointerToken` |
| Protect and validate | `T* guard.protectPointer(const std::atomic<T*>& src)`: the publish/fence/validate loop from [Protect](#protect) |
| Publish only | `guard.publishPointer(T* ptr)`: store + full fence, no validation; the caller must validate |
| Clear | `guard.reset()`, also called by the guard's destructor |
| Retire | `domain.retire(threadId, ptr, &janitor)` |
| Scan | `domain.collect(threadId)`: sorted snapshot + binary search; runs automatically every 16 retires |
| Scan all threads | `domain.collectAll()`, and `drain()` in the domain destructor |
| Debug check | `domain.isHazard(ptr)`: linear search over all slots |

### Example

`TreiberStack` (`containers/lockfree/stack.h`) pops like this:

```cpp
auto guard = _domain.makeGuard(threadIndex, 0);

for (;;)
{
    NodeType* head = guard.protectPointer(_head);
    if (!head)
        return std::nullopt;

    NodeType* next = head->next;

    if (_head.compare_exchange_weak(head, next, std::memory_order_acq_rel, std::memory_order_acquire))
    {
        std::optional<T> result { std::move(head->value) };
        guard.reset();
        _domain.retire(threadIndex, head, &_janitor);
        return result;
    }
}
```

The same code works with `EpochBasedDomain`: the guard then opens and closes an epoch critical section, and `protectPointer(_head)` becomes a plain acquire load.

### Usage rules

- Each thread must use its own, unique `threadId` in `[0, MaxThreads)`.
- Each live guard of a thread needs its own `pointerToken`. Two guards with the same token share a slot, and resetting one clears the other's protection.
- Never dereference a pointer after its guard was reset or destroyed.
- Prefer `protectPointer(src)`. After `publishPointer(ptr)`, the caller must re-read the source and check that it still points to `ptr` before dereferencing it.
- Retire a node only after it has been unlinked from the structure.
- `collectAll()` reads other threads' retire lists, so it is only safe when those threads aren't retiring at the same time, for example at shutdown.
- The `Janitor` passed to `retire` must outlive the domain's last scan, which includes the domain destructor.

### Current gaps

The implementation differs from the description above in a few places:

- **Fixed scan threshold.** A scan runs every 16 retires, regardless of `H`. With many threads or slots, a scan can free little.
- **No orphan handling.** Nodes stay in the retire list of their thread until that thread or `collectAll()` scans again.

---

## Summary

- Hazard pointers delay freeing a removed node until no thread has it in a hazard slot.
- Readers publish and validate each pointer they dereference, which costs a full fence per pointer.
- In exchange, hazard pointers are robust: a stalled thread blocks only the nodes it protects, and memory stays bounded.
- In a game engine they suit short queue and stack operations, blocking threads, and strict memory budgets. EBR suits frame-driven, traversal-heavy work.

---

## Further Reading

- M. M. Michael, *Hazard Pointers: Safe Memory Reclamation for Lock-Free Objects*, IEEE TPDS 2004. The original description of hazard pointers.
- M. Herlihy, V. Luchangco, M. Moir, *The Repeat Offender Problem: A Mechanism for Supporting Dynamic-Sized, Lock-Free Data Structures*, DISC 2002. Pass the Buck.
- T. Hart, P. McKenney, A. Demke Brown, J. Walpole, *Performance of Memory Reclamation for Lockless Synchronization*, JPDC 2007. Compares EBR, QSBR, and hazard pointers.
- P. Ramalhete, A. Correia, *Brief Announcement: Hazard Eras*, SPAA 2017.
- H. Wen et al., *Interval-Based Memory Reclamation*, PPoPP 2018.
- M. Michael, M. Wong, P. McKenney et al., *P2530: Hazard Pointers for C++26*. The standard library interface.
- Folly `hazptr` (C++): a widely used production implementation.
