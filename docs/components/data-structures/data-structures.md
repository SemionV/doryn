# Data Structures glossary

### Safe Memory Reclamation

- [Hazard Pointers](memory-reclamation/hazardPointers.md) — Hazard pointers theory: algorithm, implementation and game engine use cases.
- [Epoch-Based Reclamation](memory-reclamation/epochBasedReclamation.md) — EBR theory: algorithm, implementation and game engine use cases.

### Lock-Free Containers

- [TrackingList](containers/lockfree/trackingList.md) — lock-free append-only tracking list used for engine bookkeeping.
- [TreiberStack](containers/lockfree/treiberStack.md) — lock-free Treiber Stack implementation, which is using Hazard Pointer for memory reclamation.

