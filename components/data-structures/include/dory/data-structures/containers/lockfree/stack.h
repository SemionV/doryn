#pragma once

#include <atomic>
#include <optional>
#include <dory/types.h>
#include <dory/data-structures/memory-reclamation/janitor.h>
#include <dory/data-structures/containers/lockfree/resources/node.h>

namespace dory::data_structures::containers::lockfree
{
    /// Documentation is available here: docs/components/data-structures/containers/lockfree/treiberStack.md
    template <typename T, typename TDomain, typename TAllocator, LabelType AllocLabel = {}>
    class TreiberStack
    {
    private:
        using NodeType = resources::Node<T>;

        TDomain& _domain;
        std::atomic<NodeType*> _head { nullptr };
        TAllocator& _allocator;
        memory_reclamation::ObjectJanitor<NodeType, TAllocator> _janitor;

    public:
        explicit TreiberStack(TDomain& domain, TAllocator& allocator) noexcept :
            _domain(domain),
            _allocator(allocator),
            _janitor(allocator)
        {}

        TreiberStack(const TreiberStack&) = delete;
        TreiberStack& operator=(const TreiberStack&) = delete;

        template <typename U>
        void push(U&& value)
        {
            NodeType* node = _allocator.template allocateObject<NodeType>(AllocLabel, std::forward<U>(value));

            NodeType* oldHead = _head.load(std::memory_order_relaxed);
            do
            {
                node->next = oldHead;
            }
            while (!_head.compare_exchange_weak(
                oldHead,
                node,
                std::memory_order_release,
                std::memory_order_relaxed));
        }

        std::optional<T> pop(ThreadId threadIndex)
        {
            NodeType* head = nullptr;
            std::optional<T> result;

            {
                auto guard = _domain.makeGuard(threadIndex, 0);

                for (;;)
                {
                    head = guard.protectPointer(_head);
                    if (!head)
                        return std::nullopt;

                    NodeType* next = head->next;

                    if (_head.compare_exchange_weak(
                            head,
                            next,
                            std::memory_order_acq_rel,
                            std::memory_order_acquire))
                    {
                        result.emplace(std::move(head->value));
                        break;
                    }

                    // CAS failed; loop and re-protect the new head.
                }
            }

            // Retire after the guard is gone: the node is already unlinked, and outside the critical section
            // (EBR) the retiring thread doesn't hold back the epoch its own node is waiting for.
            _domain.retire(threadIndex, head, &_janitor);
            return result;
        }

        [[nodiscard]] bool empty() const noexcept
        {
            return _head.load(std::memory_order_acquire) == nullptr;
        }
    };
}