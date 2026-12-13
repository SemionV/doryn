# Memory Reclamation: EBR and Hazard Pointers

Both schemes live in `components/data-structures/include/dory/data-structures/memory-reclamation/`. They are two static-polymorphism (CRTP) implementations of one domain interface, so a container is written once against "a domain" and doesn't know which scheme it gets.

## The generalized interface

There are three layers.

**1. Traits (compile-time configuration).** Each scheme has a traits struct that sets the domain's types and sizes:

| Trait member | EBR (`EpochBasedDomainTraits<MaxThreads, MaxRetired>`) | HP (`HazardPointersDomainTraits<MaxThreads, SlotsPerThread, MaxRetired>`) |
|---|---|---|
| `RetiredNodeType` | `EpochRetiredNode` (ptr, janitor, `retireEpoch`) | `RetiredNode` (ptr, janitor) |
| `RetireListType` | `RetireList<EpochRetiredNode, N>` | `RetireList<RetiredNode, N>` |
| `GuardType` | `Guard<EpochBasedDomain<…>>` | `Guard<HazardPointersDomain<…>>` |
| `pointerSlotsPerThread` | `numeric_limits<SizeType>::max()` (no real slots) | `SlotsPerThread` |

**2. `MemoryReclamationDomain<TImpl, TTraits>` (`domain.h`).** This is the CRTP base, built on `dory::Base` and its `implRef()`. It owns what both schemes share:

- **Per-thread retire lists:** `std::array<RetireListType, maxThreads> _retired`.
- **Public API:** `enter`, `leave`, `getSlotIndex`, `occupyPointerSlot` (two overloads: raw pointer and atomic source), `clearPointerSlot`, `tryAdvanceEpoch`, `retire`, `collect`. Each one forwards to `xxxImpl` on the derived class, so there are no virtual calls.
- **`makeGuard(threadId, pointerToken)`:** maps the token to a slot and returns a `GuardType`.
- **`collectAll()` / `drain()`:** guarded by an `atomic_flag`; they advance the epoch once and then collect every thread's retire list. The destructor calls `drain()`.

The interface is a superset of what each scheme needs. Each implementation turns the hooks it doesn't need into no-ops:

| Hook | EBR | HP |
|---|---|---|
| `enter` / `leave` | publish local epoch + `active` flag | no-op |
| `getSlotIndex` | returns 0 | `threadId * slotsPerThread + token` |
| `occupy…` / `clearPointerSlot` | no-op; atomic variant is a plain `load(acquire)` | store into the hazard slot (atomic variant uses the load/publish/re-validate loop) |
| `tryAdvanceEpoch` | advances the global epoch | no-op |
| `collect` | free nodes with `global - retireEpoch >= 2` | snapshot hazards, sort, free nodes not found by `binary_search` |

**3. `Guard<TDomain>` (`guard.h`).** This is a move-only RAII handle that is the same for both schemes:

- **Constructor:** calls `domain.enter()`. This is the EBR critical section.
- **`publishPointer(T* ptr)` / `protectPointer(const std::atomic<T*>& src)`:** occupy the guard's slot. The first only publishes; the second loads, publishes and validates, and returns the pointer. This is the HP publish.
- **`reset()`:** clears the slot.
- **Destructor:** calls `leave()` and then `reset()`.

So one guard expresses both "I'm in a critical section" (EBR) and "I hold this pointer" (HP).

**Deletion** is type-erased through `Janitor` (`janitor.h`), an interface with a virtual `cleanup(void*)`. `ObjectJanitor<T, TAllocator>` deallocates through the engine allocator. Retired nodes store `{void*, Janitor*}`, so one retire list can hold objects of mixed types. `RetireList::reclaimIf(pred)` compacts the list in place and calls the janitor on each node the predicate accepts.

## EBR (`epochBasedReclamation.h`)

- **State:** a cache-line-aligned `_globalEpoch` (starts at 1), plus a per-thread `ThreadEpochState {localEpoch, active}`, each padded to a cache line.
- **`enterImpl`:** sets `active = true`, then loops: announce the epoch in `localEpoch`, `seq_cst` fence, re-read the global epoch, and stop once it hasn't moved.
- **`tryAdvanceEpochImpl`:** a `seq_cst` fence, then a scan of the threads. If any active thread has `local <= current`, it gives up. Otherwise it CASes `current → current + 1`.
- **`retireImpl`:**
  - Tags the node with the current epoch, read after a `seq_cst` fence so the node's unlink is visible first.
  - If the list is full, it collects first, and asserts if the list is still full (reclamation stalled).
  - Every 8 retires it tries to advance the epoch and then collects.
- **`collectImpl`:** frees nodes whose age is at least 2. Age is computed as `global - retireEpoch` with unsigned arithmetic, so it stays correct if the epoch counter wraps.

## Hazard pointers (`hazardPointers.h`)

- **State:** a flat array of cache-line-aligned `HazardSlot`s, with `maxThreads * slotsPerThread` entries.
- **Protect:** the classic loop: publish the candidate to the slot, `seq_cst` fence, re-load the source; the re-loaded value is the next candidate until it is stable. `publishPointer` is the store + fence without validation.
- **`retireImpl`:** pushes the node. If the list is full it collects first. Every 16 retires it scans.
- **`collectImpl`:** a `seq_cst` fence, then snapshots the non-null hazards into a stack array, sorts them, and reclaims every retired node whose pointer is not in the snapshot. There's also a linear `isHazard()` helper.

## Consumer example

`TreiberStack<T, TDomain, TAllocator>` (`containers/lockfree/stack.h`) is generic over `TDomain`:

1. `pop` takes `_domain.makeGuard(tid, 0)`.
2. It reads the head with `guard.protectPointer(_head)`.
3. It CASes the head forward.
4. It calls `guard.reset()`, then `_domain.retire(tid, head, &_janitor)`.

With EBR the same code works: the guard opens and closes the epoch critical section, and protect becomes a plain acquire load. The tests in `tests/unit-tests/src/data-structures/treiberStack.cpp` run every case with both domains.

## Known issues

Numbers are kept stable, so fixed items stay in the list.

### Fixed

1. ~~**No full fence between publishing and validating.**~~ `seq_cst` fences after publishing (`enterImpl`, `occupyPointerSlotImpl`), before scanning (`tryAdvanceEpochImpl`, HP `collectImpl`), and before EBR `retireImpl` reads the epoch.
2. ~~**`const_cast` in the epoch CAS.**~~ `current` in `tryAdvanceEpochImpl` is no longer `const`, so a failed `compare_exchange_strong` can write the observed value into it.
3. ~~**EBR never advances while any thread is active.**~~ `tryAdvanceEpochImpl` now blocks only on active threads with `local != current`, the standard EBR rule. A thread that already announced the current epoch no longer blocks, so the maintenance step in `retireImpl` can advance while the retiring thread is inside its critical section. Tests: `RepeatedCriticalSectionsReclaimWithoutDrain`, `GuardHeldAcrossRetiresStopsReclamationAfterOneAdvance`.
4. ~~**`drain()` leaks in EBR.**~~ `drain()` now advances twice (once itself, once in `collectAll()`) before collecting, which completes a full grace period when threads are quiescent. Active threads still block the advances, so it stays safe. Tests: `DrainFreesNodesRetiredInTheCurrentEpoch`, `DrainDoesNotFreeNodesAnActiveThreadMayStillUse`, and `TreiberStackPayloadTest/EpochBased.NoPayloadInstancesRemainAfterDrain` now passes.
5. ~~**The base destructor calls into the derived class after the derived part is destroyed.**~~ `~MemoryReclamationDomain` no longer drains; `EpochBasedDomain` and `HazardPointersDomain` call `drain()` in their own destructors.
7. ~~**Retire list overflow leaks nodes (EBR).**~~ A full EBR list is sealed into an overflow block from the block allocator (see [Overflow blocks](#overflow-blocks-issue-7)), so `retire` never drops a node. Hazard pointers can't overflow thanks to a `static_assert` on the list size. The Treiber stack tests fail on any assert through `AssertCountingTest`, and all stress tests pass for both domains without leaks.
18. ~~**`RetireList::reclaimIf` kept nodes without a janitor forever.**~~ They now leave the list. Before, they filled the list and pushed out real nodes. Test: `ScanRemovesNodesWithNullJanitorSoTheyDoNotFillTheRetireList`.

### Open: correctness

6. **`collectAll()` races with owners' `retire()`.** It is public and walks other threads' non-atomic `RetireList`s. The `_collecting` flag only stops two `collectAll`s running at once, not a `collectAll` running alongside a thread's own retire. It's only safe once threads are quiescent, for example at shutdown.
8. **Nested EBR guards end the outer critical section.** There is no per-thread nesting counter, so the inner guard's destructor sets `active = false` while the outer guard is still in use.
9. **Domain outlives the janitor in the tests.** The tests declare the domain before the allocator and the stack, so the domain is destroyed last and its `drain()` calls `cleanup` on the stack's already-destroyed `ObjectJanitor`, through an already-destroyed allocator. Declare the domain last, or drain in the stack's destructor.
10. **`TreiberStack` has no destructor.** Nodes still on the stack when it is destroyed are never freed.
17. **The unit test binary aborts when run as a whole.** `FreeListArray.Stress_AddRetire_6Threads_Barrier` installs global assert handlers that call `std::exit(EXIT_FAILURE)` and never removes them. Every later assert then ends the process; today that's only `SystemAllocatorTests.allocateObject` (alignment assert). Without that test, all 171 tests pass.

### Open: quality and design

11. **Fixed HP scan threshold.** A scan runs every 16 retires regardless of `H = maxThreads × slotsPerThread`. With `H ≥ 16`, a scan can free almost nothing. The threshold should scale with `H`, for example `R = 2H`.
12. **Duplicated retire logic.** The two `retireImpl`s are nearly identical (full check, push, periodic maintenance). The `TODO: generalize retire/collect` comments in `domain.h` are still open.
13. **Missing includes.** `types.h` uses `u32` without `<dory/types.h>`; `retireList.h` and `domain.h` use `std::array` and `assert::debug` without including them.
14. **`noexcept` mismatch.** `retire` and `collect` are `noexcept`, but `Janitor::cleanup` isn't. The `Guard` move constructor isn't `noexcept`.
15. **Inconsistent visibility.** EBR's `*Impl` methods are public, HP's are private and reached through the `friend` declaration.
16. **No orphan handling and fixed thread indices.** Retired nodes stay in their thread's list until that thread or `collectAll()` collects again. Threads must be given a unique index up front.

## Overflow blocks (issue 7)

Implemented in `epochBasedReclamation.h`.

- **Traits:** `EpochBasedDomainTraits<MaxThreads, MaxRetiredPerThread, TAllocator>`, where `TAllocator` is a `GeneralAllocator` for overflow blocks. The domain constructor takes the allocator instance: `EpochBasedDomain<Traits> domain(blockAllocator)`. Containers such as `TreiberStack` are unchanged.
- **Retire:** when the list is still full after advancing and collecting, its contents are copied into a `RetireBlock {next, sealEpoch, list}` tagged with the current global epoch, and the block is appended to the thread's sealed list. The global epoch never goes back, so `sealEpoch` is at least every node's retire epoch.
- **Collect:** frees sealed blocks from the oldest end while `global - sealEpoch >= 2`, and stops at the first younger block.
- **Reuse:** up to `maxCachedBlocksPerThread` (2) emptied blocks stay in a per-thread free list. The rest go back to the allocator, and the destructor releases everything. Only the owning thread touches its blocks (plus `collectAll`/`drain` at quiescence), so there are no atomics and no ABA problem.
- **Growth:** unlimited, as EBR requires. `getMaxSealedBlockCount()` reports the high-water mark.
- **Measured** with a standalone probe (8 threads, 200k retires, list size 128, Debug): 0 dropped nodes, all nodes freed by the end of `drain()`, at most 11–60 blocks per thread during stalls, about 3 KB each.
- **Allocation failure** is the only remaining way to drop a node: `retire` raises a release assert.
