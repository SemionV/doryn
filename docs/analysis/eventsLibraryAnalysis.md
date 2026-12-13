# Events Library Analysis (`core-generic/include/dory/core/events.h`)

This document analyzes the current event system: how it is built, how the engine uses it, its strengths and weaknesses, and concrete problems in the implementation. The last section turns these findings into requirements and design options for a new, lock-free event system.

---

# 1. Architecture

`events.h` contains roughly 400 lines of templates, organized in five layers. Each layer builds on the one before it.

```
Layer 5  Engine glue        DispatcherCannon / DispatcherCannonBuffer   (implementation:: policies)
Layer 4  Multi-event hubs   EventHub → EventCannon / EventCannonBuffer  (one mixin per event type)
Layer 3  Buffering          EventBuffer                                 (double buffer + mutex)
Layer 2  Single event       Event → EventDispatcher                     (handler registry + invoke)
Layer 1  Handler wrappers   Callable → CallableFunction / CallableMemberFunction
```

## 1.1 Handler wrappers: `Callable`

- `Callable<Ts...>` is an abstract base class with a virtual `operator()(Ts...) const`.
- `CallableFunction<Ts...>` wraps a `std::function<void(Ts...)>`.
- `CallableMemberFunction<T, Ts...>` stores a `(T*, void (T::*)(Ts...))` pair.

Each handler is allocated with `std::make_shared`. Calling one costs a `shared_ptr` dereference, a virtual call, and, for lambdas, the `std::function` indirect call. That is three indirections, with up to two heap allocations per handler.

## 1.2 Single event: `Event<Ts...>` and `EventDispatcher<Ts...>`

`Event<Ts...>` is the handler registry. It contains:

- `idCounter`: a plain `size_t` that hands out handler keys.
- `handlers`: a `std::map<KeyType, shared_ptr<Callable>>`. These are the regular handlers, called in key order, which is the order they were attached.
- `_handlers`: a `std::unordered_map<KeyType, shared_ptr<ResourceHandle<std::function>>>`. These are "library-aware" handlers: a handler is skipped and removed once the library (DLL/SO) that owns it is unloaded.

Its API:

- `attachHandler(F&&)` and `operator+=` for callables.
- `attachHandler(T*, memberFn)` for member functions.
- `attachHandlerLib(handle)` for library-aware handlers.
- `detachHandler(key)`.

`EventDispatcher<Ts...>` adds `operator()(Ts...)`. It calls every handler in `handlers` **synchronously on the calling thread**. Then it calls every live handler in `_handlers` and erases the expired ones.

## 1.3 Buffering: `EventBuffer<TDataContext, TEventData>`

`EventBuffer` uses two `std::vector<TEventData>` buffers, accessed through two pointers that are swapped, plus one `std::mutex`.

- `addCase(event)` locks the mutex and appends the event to the **back** buffer.
- `submitCases(dispatcher, context)` locks the mutex, swaps the buffers, calls the dispatcher for each event in the **front** buffer, ignores any `std::exception`, and clears the buffer. **The lock is held for the whole dispatch.**

## 1.4 Multi-event hubs

These classes combine many event types into one object through variadic inheritance.

- `EventController<Ctx, E>` holds one `EventDispatcher<Ctx&, E&>`.
- `EventHub<Ctx, Es...>` inherits one `EventController` per event type. It provides typed `attach<E>(…)` / `detach<E>(key)` and selects the dispatcher with `getDispatcher<E>()`.
- `EventCannon<Ctx, Es...>` is an `EventHub` with `fire<E>(ctx, event)`, which dispatches immediately and synchronously.
- `EventCannonBuffer<EventHub<Ctx, Es...>>` is an `EventHub` that also inherits one `EventBufferController` (an `EventBuffer`) per type:
  - `charge<E>(event)` enqueues an event.
  - `fireAll(ctx)` drains every buffer in the order of `Es...` (a fold expression).
- Partial specializations accept either a `generic::TypeList<Es...>` or a pack.

## 1.5 Engine glue

`ListenerImpl`, `DispatcherImpl`, `DispatcherBufferImpl` and `DispatcherTopImpl` plug these hubs into the engine's `implementation::Implementation` policy framework, so that one object implements the virtual interfaces in `core-interfaces/include/dory/core/events/interface.h`:

| Interface | Methods |
|---|---|
| `IEventsListener<Es...>` | `attach(std::function<void(DataContext&, E&)>)`, `detach(key, const E&)` |
| `IEventsDispatcher<Es...>` | `fire(DataContext&, E&)` |
| `IEventsBufferDispatcher<Es...>` | `charge(E)`, `fireAll(DataContext&)` |

`EventBundle<Es...>` and `EventBufferBundle<Es...>` group event types and name the matching listener and dispatcher interfaces. Two aliases build the concrete objects:

- `DispatcherCannon<IListener, IDispatcher, Events>`: immediate dispatch.
- `DispatcherCannonBuffer<IListener, IDispatcher, Events>`: buffered dispatch.

Both are registered in the `Registry` under the bundle's `IListener` and `IDispatcher` interfaces (`examples/game/engine/include/dory/game/setup.h:23-46`).

---

# 2. Usage in the Engine

## 2.1 Registered bundles (`examples/game/engine/src/setup.cpp:89-96`)

| Bundle | Kind | Events |
|---|---|---|
| `pipeline` | immediate | `Initialize`, `Stop` |
| `application` | immediate | `Exit` |
| `script` | immediate | `Run` (holds `std::string`, `std::map<std::string, std::any>`) |
| `io` | buffered | `KeyPressEvent` |
| `window` | buffered | `Close`, `Resize`, `KeyboardEvent` |
| `display` | buffered | `DisplayConnected`, `DisplayChanged`, `DisplayDisconnected` |
| `filesystem` | buffered | `FileModified` (holds `std::filesystem::path`) |
| `scene` | buffered | `LinearMovementComplete`, `RotationMovementComplete`, … |

## 2.2 Producers and threads

| Producer | Thread | API |
|---|---|---|
| GLFW window callbacks (`glfwWindowSystemDevice.cpp:47,130,140`) | main | `charge` |
| GLFW display polling (`glfwDisplaySystemDevice.cpp:82-115`) | main | `charge` |
| stdin polling (`standardIoDeviceUnix.cpp:70`, `standardIoDeviceWin32.cpp:106`) | **own `std::jthread`** | `charge` |
| efsw file watcher (`fileWatcherDevice.cpp:26`) | **efsw worker thread** | `charge` |
| Movement controller (`movementController.cpp:51,74`) | main (pipeline update) | `charge` |
| Pipeline, script, application, terminal | main | `fire` (immediate) |

The only consumer of buffered events is the `EventDispatcher` controller (`core/src/controllers/eventDispatcher.cpp:33-36`). It runs once per pipeline update on the main thread and drains the buffers in this fixed order: `window`, `io`, `filesystem`, `scene`. The `display` bundle is never drained there.

## 2.3 Subscribers

Subscribers call `IListener::attach` with lambdas that capture `this`. Examples:

- `applicationDirector.cpp:20-38`
- `game.h:118,145,149`
- `mainSceneKeyboardHandler.cpp:22`
- `terminalDevice.cpp:63`

Only `TerminalDevice` keeps the key and detaches later. All other call sites discard the key.

## 2.4 Typical flows

```cpp
// Immediate
dispatcher->fire(context, events::application::Exit{});

// Buffered: any thread enqueues; the main thread drains once per frame
dispatcher->charge(events::window::Resize{ id, system, w, h });
...
windowDispatcher->fireAll(context);

// Subscribe / unsubscribe
auto key = listener->attach([this](DataContext& ctx, events::io::KeyPressEvent& e) { ... });
listener->detach(key, events::io::KeyPressEvent{});   // dummy instance selects the overload
```

---

# 3. Pros

- **Strong typing.** Events are plain structs. Handlers receive the exact type, with no casts or string IDs.
- **Static dispatch structure.** The event → dispatcher mapping is resolved at compile time through mixin inheritance. Looking up a dispatcher costs nothing at runtime.
- **Two delivery modes.** Immediate (`fire`) and deferred (`charge` / `fireAll`) cover synchronous notifications and cross-thread input.
- **Producers on other threads.** The mutex-protected double buffer makes `charge` safe from background threads (stdin, file watcher), and handlers always run on the main thread.
- **Deterministic consumption point.** Buffered events are handled at a known point in the frame.
- **Interface separation.** Systems depend only on `IListener` / `IDispatcher` interfaces from the registry. Implementations can be swapped per bundle.
- **Handler order is stable.** `std::map` keyed by an increasing counter calls handlers in attach order.
- **Library awareness was planned for.** `_handlers` with `ResourceHandle` addresses handlers whose code lives in an unloaded extension, a real hot-reload problem.
- **Buffer memory is reused.** The vectors are cleared but not shrunk, so steady-state frames don't allocate for the buffer storage itself.

---

# 4. Cons

- **Not thread-safe except for `charge`.** Attaching, detaching and dispatching are unsynchronized (see the problems below).
- **High per-handler cost.** A `shared_ptr` + virtual call + `std::function` per handler, plus an allocation per attach. A tree-based `std::map` iteration is cache-unfriendly.
- **Heavy template machinery.** Five layers of templates and policy classes to implement fan-out to a list of functions. It is hard to read and slow to compile, and errors are hard to diagnose.
- **No subscription lifetime management.** No RAII token, no automatic detach, no owner tracking.
- **Coarse locking on the buffered path.** One mutex per event type, held during the entire dispatch.
- **No cross-type ordering.** Buffered events are delivered grouped by type and bundle, not in the order they were produced.
- **Unbounded, allocating payloads.** Events carry `std::string`, `std::map`, `std::any` and `std::filesystem::path`, which allocate on the producer thread and are copied several times.
- **Errors are hidden.** Exceptions from buffered handlers are silently swallowed.

---

# 5. Problems in the Implementation

Severity: **High** means undefined behaviour or a deadlock that is reachable in normal use. **Medium** means incorrect behaviour or a latent hazard. **Low** means a code-quality or performance issue.

## 5.1 Concurrency

| # | Severity | Problem | Location |
|---|---|---|---|
| C1 | High | **Handler registry is not synchronized.** `idCounter++`, `handlers.emplace`, `handlers.erase` and the dispatch loop all touch `std::map` / `std::unordered_map` without a lock. Any `attach`/`detach` concurrent with a dispatch or another attach is a data race. The code acknowledges this in its own TODOs. Today it is safe only because every attach, detach and dispatch happens on the main thread. Extensions and future job-system code would break that assumption. | `events.h:77,81,125,145` |
| C2 | High | **Detaching inside a handler invalidates the iterator.** `EventDispatcher::operator()` iterates `handlers` with a range-for. If a handler detaches *itself* (for example a one-shot handler) or the next handler, the current node is erased and the loop continues from a dangling iterator. Attaching during dispatch is safe for `std::map`, and the new handler *is* called in the same dispatch because its key is the largest. For `_handlers` (`unordered_map`), an insert during dispatch can rehash and invalidate the iterators. | `events.h:169,178` |
| C3 | High | **Self-deadlock when a buffered handler charges the same event type.** `submitCases` holds the non-recursive `std::mutex` while it calls handlers. A handler that calls `charge<E>` for the same `E` (for example re-queuing a retry, or a scene event handler that emits another scene event of the same type) calls `addCase`, which locks the same mutex: deadlock. | `events.h:213,220-236` |
| C4 | Medium | **Producers block for the whole dispatch.** Because the lock covers dispatch, the stdin and efsw threads stall until every handler of that type has finished. Only the buffer swap needs the lock. The TODO says "system call on main thread". The real cost is contention and priority inversion, not the uncontended path. | `events.h:220` |
| C5 | Medium | **Synchronous `fire` is re-entrant without bounds.** A handler can `fire` another immediate event, including the same one, recursively. Nothing guards the depth. Combined with C2, a nested dispatch that detaches handlers corrupts the outer iteration. | `events.h:164-192` |

## 5.2 Correctness and API

| # | Severity | Problem | Location |
|---|---|---|---|
| A1 | High | **Handlers outlive their owners.** Most subscribers capture `this` and discard the key, so the handler is never detached. When a director, controller or device is destroyed before the hub (scene reload, extension unload), the next event calls into freed memory. | `applicationDirector.cpp:20-38`, `game.h:118,145,149`, `mainSceneKeyboardHandler.cpp:22` |
| A2 | High | **Library-aware handlers are not wired in.** `ListenerImpl::attach` uses the plain `attach(std::function)` path, and `attachHandlerLib` has no callers. A lambda attached from an extension DLL stays in `handlers` after the DLL is unloaded. The next dispatch jumps into unmapped code. | `events.h:115,347-350` |
| A3 | Medium | **`detachHandler` ignores `_handlers`.** Library handlers can't be detached explicitly. They are only removed when their library expires. Both maps share one key space, so a library handler's key passed to `detach` silently does nothing. | `events.h:123-126` |
| A4 | Medium | **Keys are untyped and per-dispatcher.** `EventKeyType` is a bare `size_t` counter that every dispatcher starts at 0. A key obtained for event `A` passed to `detach<B>` silently removes an unrelated handler of `B`. The interface also needs a dummy event instance just to select the overload: `detach(key, KeyPressEvent{})`. | `events.h:67,77`, `interface.h:14`, `terminalDevice.cpp:75` |
| A5 | Medium | **Exceptions are swallowed silently.** `catch(const std::exception&) {}` hides handler failures. When one handler throws, the remaining handlers for that event are skipped. A non-`std::exception` escapes `submitCases` before `clear()`. The stale events then stay in the buffer and are delivered again (out of order, mixed with new ones) on the next swap. | `events.h:228-236` |
| A6 | Medium | **Delivery order is grouped by type.** `fireAll` drains `Close`, then all `Resize`, then all `KeyboardEvent`, then the next bundle in controller order. Real event order (key press → resize → close) is lost. Latency is also inconsistent: an event charged during `fireAll` into a buffer that is drained later in the same frame is delivered that frame; into one already drained, the next frame. | `events.h:328-331`, `eventDispatcher.cpp:33-36` |
| A7 | Medium | **`display` bundle is never drained.** Display events are charged but `EventDispatcher::update` has no `fireAll` for them, and there is no other `fireAll` call site, so they accumulate without bound and no listener ever receives them. | `eventDispatcher.cpp:23-37` |
| A8 | Low | **Unusable overload.** `template<typename F> operator+=(std::function<…>&&)` has a non-deducible `F` and can't be called without explicit template arguments. | `events.h:103-107` |
| A9 | Low | **`const` vs non-`const` event types are brittle.** `fire(const TEvent&)` looks up `getDispatcher<const TEvent>()`, which compiles only if the bundle declares `const E`. Bundles mix `const` (pipeline, script) and non-`const` (io, window) types, so a dispatcher `fire` with the wrong constness fails to compile. | `events.h:286-297` |
| A10 | Low | **Hidden copies.** `addCase(const T&)` does `std::move(eventData)` on a `const` reference, which is a copy. The interface `charge(TEvent)` takes the event by value and then forwards it by `const&`, adding another copy. With path or string payloads, each copy allocates. | `events.h:211-215,377-380` |
| A11 | Low | **Dead code and include hygiene.** The unused `expiredHandles` vector in the first dispatch block. `Callable::invoke` is a wrapper with no added value. `<map>`, `<unordered_map>` and `<vector>` are not included. `allocators.h` is included but unused. | `events.h:7-9,167,17-21` |

## 5.3 Performance

| # | Problem |
|---|---|
| P1 | 1–2 heap allocations per `attach` (`make_shared` + `std::function` capture storage); the TODO at `events.h:37` notes this. |
| P2 | Three indirect jumps per handler call; iterating `std::map` follows pointers through a tree (poor locality). |
| P3 | One mutex lock per `charge`, and one per event type per frame on the consumer side even when the buffer is empty. |
| P4 | Allocating payload types (`std::string`, `std::any`, `std::map`, `std::filesystem::path`) are built on producer threads and copied 2–3 times before delivery. |
| P5 | Handler maps are walked even when empty; `_handlers` costs an extra loop and a temporary `std::vector` on every dispatch. |

---

# 6. Requirements for the New Event System

These follow from the problems above:

1. **Thread-safe subscribe/unsubscribe** from any thread, including during dispatch (fixes C1, C2, C5).
2. **Producers never block on consumers.** `charge` is wait-free or lock-free and never holds a lock that a handler can also take (fixes C3, C4).
3. **Defined re-entrancy.** Events emitted during dispatch go deterministically to the next drain (fixes C3, A6).
4. **Lifetime safety.** RAII subscription tokens, owner tagging (object or library), and bulk unsubscribe on library unload (fixes A1, A2, A3).
5. **Typed, unforgeable handles.** `Subscription<E>` instead of a bare `size_t` (fixes A4).
6. **Order preservation** where it matters: a single stream or sequence numbers (fixes A6).
7. **Explicit error policy.** Handlers are `noexcept`, or exceptions are logged and reported (fixes A5).
8. **No allocation on the hot paths.** Fixed-size or pooled payloads, a small-buffer delegate instead of `shared_ptr<Callable>` + `std::function` (fixes P1–P5).

---

# 7. Design Options with Lock-Free Data Structures

An event system has two different concurrency problems. They call for different lock-free tools.

## 7.1 Subscriber registry: read-mostly, use copy-on-write with EBR

Handlers are read on every dispatch and changed rarely. This is the RCU pattern described in `docs/components/data-structures/memory-reclamation/epochBasedReclamation.md`:

```
struct HandlerTable { u32 count; Delegate handlers[]; };   // immutable once published
std::atomic<HandlerTable*> table;

dispatch:    guard = domain.enter(); t = table.load(acquire); for h in t: h(ctx, e); leave
subscribe:   lock writer mutex (rare); copy table + new entry; table.store(new, release);
             domain.retire(old)
unsubscribe: same, copying without the entry
```

- Dispatch takes no lock and iterates a contiguous array, so it is cache-friendly.
- Subscribing or unsubscribing during dispatch is safe. The running dispatch keeps its snapshot, and the change applies to the next one (fixes C2 by design).
- Writers can serialize on a plain mutex. Subscriptions are rare, and only the read side needs to be lock-free.
- Store `owner` and `library` IDs with each entry so `unsubscribeAll(owner)` / `unsubscribeLibrary(lib)` publish one new table.
- **Prerequisite:** fix the EBR issues already identified (missing `seq_cst` fences, nested-guard counter, advance condition, `drain`). Nested guards matter here because a handler may dispatch another event.
- **Alternative:** a frame-based QSBR. Retire old tables and free them two frames later, which needs no guards at all if dispatch only happens inside the frame loop.

## 7.2 Event queues: write-heavy, avoid node reclamation entirely

Producers are a few known threads (main, stdin, file watcher, later job workers). The consumer is normally one thread per drain point. In order of preference:

| Option | Structure | Reclamation needed | Notes |
|---|---|---|---|
| **A. Per-producer SPSC rings** | One bounded ring per (producer thread × stream) | None | Wait-free; no shared cache lines between producers. The consumer merges rings at drain time; add a sequence number if cross-producer order matters. |
| **B. Bounded MPSC/MPMC ring** (Vyukov bounded queue) | One fixed-capacity array with per-slot sequence counters | None | Lock-free, no allocation, keeps the global enqueue order. Must decide on overflow: drop, spill, or block. |
| **C. Intrusive MPSC list** (Vyukov) | Producers `exchange` the tail; nodes from a pool | Pool-managed; nodes are reused only after the consumer is done | Unbounded. Good when bursts are unpredictable. |
| **D. Node-based MPMC queue** (Michael–Scott) | Linked nodes | **Yes**, needs EBR or hazard pointers | Only worth it with several concurrent consumers, which the engine doesn't currently have. |

Recommendation: **bounded rings (A or B)** for input, window and file events. They need no reclamation, are allocation-free, and bound memory. Keep the node-based queue plus EBR/HP for job-system use, where several consumers are real.

## 7.3 Double-buffer swap without a mutex

To swap the buffers with an atomic, the consumer must know that no producer is still writing into the old buffer. Options:

- **Per-producer buffers** (option A). There is nothing to swap; the consumer reads up to each ring's published tail.
- **Epoch per buffer.** Producers `enter` before writing and `leave` after. The consumer swaps the pointer and then waits for a grace period before reading the old buffer. This is EBR used as a barrier instead of for reclamation.
- **Reservation counters.** Producers `fetch_add` a write index plus a "committed" counter. The consumer swaps, then spins until `committed == reserved` (bounded and short).

## 7.4 Delivery model

- **One ordered stream per bundle, or globally.** Use type-erased entries `{typeId, seq, payload[N]}` and a jump table from `typeId` to handler table. This keeps the real event order (fixes A6). Alternatively, keep per-type queues but stamp a global `seq` (`fetch_add`) and k-way merge at drain time.
- **Drain cut-off.** Read the tail once at the start of the drain, and deliver everything up to it. Events produced during the drain wait for the next frame (fixes C3, A6).
- **Payloads.** Use trivially copyable, fixed-size events. Replace `std::string` / `std::filesystem::path` / `std::any` with interned IDs or handles into a frame arena owned by the producer side.
- **Handlers.** Use a `Delegate` of `{void* ctx, void(*fn)(void*, DataContext&, const E&)}`, or a small-buffer callable, stored by value in the handler table: one indirect call and no allocation.
- **Immediate events.** Keep a synchronous `fire` for main-thread notifications such as pipeline lifecycle. It uses the same snapshot table, so re-entrant subscribe/unsubscribe is safe. Optionally add a debug-only recursion depth limit.

## 7.5 Lifetime

```cpp
class Subscription          // move-only, typed by event
{
    EventChannel<E>* _channel;
    SubscriptionId   _id;   // generation-tagged: {index, generation}
public:
    ~Subscription() { if (_channel) _channel->unsubscribe(_id); }
};
```

- Generation-tagged IDs make stale or foreign handles detectable instead of silently removing another handler.
- Extensions register through a scope tied to their `LibraryHandle`. On unload, the library manager calls `unsubscribeLibrary(handle)` **before** unmapping the code, and then waits for a grace period (EBR `synchronize`) so that no dispatch is still running inside the library.

## 7.6 Validation plan

- Unit tests for subscribe/unsubscribe during dispatch, self-unsubscribe, nested `fire`, and charging the same type from inside a handler.
- Multithreaded stress tests, with N producers and 1 consumer, checking ordering, no loss and no duplication. Reuse the structure of the `HazardTreiberStackStressTest` suite.
- Run all of them under ThreadSanitizer and AddressSanitizer in CI.
- Benchmark against the current implementation: dispatch cost per handler, `charge` latency under contention, and allocations per frame.

---

# 8. Summary

The current events library is type-safe and well integrated with the registry, and its buffered path makes cross-thread input work. It is not safe beyond that one case: the handler registry is unsynchronized, modifying it during dispatch is undefined behaviour, a handler that re-charges its own event type deadlocks, and handler lifetimes are unmanaged, both for objects and for extension libraries. The per-handler cost (`shared_ptr` + virtual + `std::function`) and allocating payloads also make it unsuitable for high-frequency events.

For the new system, split the problem into two parts:

- An **EBR or frame-QSBR protected copy-on-write handler table** for subscriptions.
- **Bounded, reclamation-free rings** (per-producer SPSC or Vyukov MPSC) for the event streams.

Add typed RAII subscriptions, owner/library tagging, sequence-ordered drains with a fixed cut-off, and POD payloads. This addresses every High and Medium issue listed above, and restricts the memory reclamation work to the one place where it is really needed.
