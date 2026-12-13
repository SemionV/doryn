#pragma once

#include <algorithm>
#include <array>
#include <atomic>

#include <dory/types.h>
#include <dory/constants.h>
#include <dory/macros/assert.h>

#include "janitor.h"
#include "retireList.h"
#include "guard.h"
#include "domain.h"

namespace dory::data_structures::memory_reclamation::ebr
{
    struct EpochRetiredNode: public RetiredNode
    {
        u64 retireEpoch = 0;
    };

    struct alignas(constants::CacheLineSize) ThreadEpochState
    {
        std::atomic<u64> localEpoch{0};
        std::atomic<bool> active{false};
    };

    template <typename TDomainTraits>
    class EpochBasedDomain;

    //A full retire list sealed with the epoch it was sealed in. Allocated only while reclamation is stalled.
    template <typename TRetireList>
    struct RetireBlock
    {
        RetireBlock* next = nullptr;
        u64 sealEpoch = 0;
        TRetireList list {};
    };

    //TAllocator is a GeneralAllocator used for overflow blocks
    template<SizeType MaxThreads, SizeType MaxRetiredPerThread, typename TAllocator>
    struct EpochBasedDomainTraits
    {
        using RetiredNodeType = EpochRetiredNode;
        using RetireListType = RetireList<RetiredNodeType, MaxRetiredPerThread>;
        using RetireBlockType = RetireBlock<RetireListType>;
        using AllocatorType = TAllocator;
        using GuardType = Guard<EpochBasedDomain<EpochBasedDomainTraits>>;
        static constexpr SizeType maxThreads = MaxThreads;
        static constexpr SizeType maxRetiredPerThread = MaxRetiredPerThread;
        static constexpr SizeType pointerSlotsPerThread = std::numeric_limits<SizeType>::max();
        //Emptied overflow blocks kept per thread for reuse, the rest go back to the allocator
        static constexpr SizeType maxCachedBlocksPerThread = 2;
    };

    template <typename TDomainTraits>
    class EpochBasedDomain: public MemoryReclamationDomain<EpochBasedDomain<TDomainTraits>, TDomainTraits>
    {
        friend class MemoryReclamationDomain<EpochBasedDomain, TDomainTraits>;

    private:
        using RetireBlockType = typename TDomainTraits::RetireBlockType;

        //Overflow blocks of one thread, only touched by the owning thread (and by collectAll/drain at quiescence)
        struct alignas(constants::CacheLineSize) ThreadOverflowState
        {
            RetireBlockType* sealedHead = nullptr; //oldest sealed block, the list is ordered by sealEpoch
            RetireBlockType* sealedTail = nullptr;
            RetireBlockType* freeBlocks = nullptr;
            SizeType freeBlockCount = 0;
            SizeType sealedBlockCount = 0;
            SizeType maxSealedBlockCount = 0;
        };

        alignas(constants::CacheLineSize) std::atomic<u64> _globalEpoch {1};
        std::array<ThreadEpochState, TDomainTraits::maxThreads> _threads {};
        std::array<ThreadOverflowState, TDomainTraits::maxThreads> _overflow {};
        typename TDomainTraits::AllocatorType& _allocator;

    public:
        explicit EpochBasedDomain(typename TDomainTraits::AllocatorType& allocator):
            _allocator(allocator)
        {}

        EpochBasedDomain(const EpochBasedDomain&) = delete;
        EpochBasedDomain& operator=(const EpochBasedDomain&) = delete;

        ~EpochBasedDomain()
        {
            this->drain();

            for (ThreadOverflowState& overflow : _overflow)
            {
                // Sealed blocks can only survive drain() if a thread is still inside a critical section.
                assert::release(overflow.sealedHead == nullptr, "EBR domain destroyed while a thread is still in a critical section, retired nodes are leaked");

                releaseBlocks(overflow.sealedHead);
                releaseBlocks(overflow.freeBlocks);
            }
        }

        //Largest number of overflow blocks any thread held at once. Only meaningful while no thread retires.
        [[nodiscard]] SizeType getMaxSealedBlockCount() const noexcept
        {
            SizeType result = 0;
            for (const ThreadOverflowState& overflow : _overflow)
                result = std::max(result, overflow.maxSealedBlockCount);

            return result;
        }

        static SizeType getSlotIndexImpl(ThreadId threadId, PointerToken pointerToken)
        {
            return {};
        }

        void enterImpl(ThreadId threadId)
        {
            ThreadEpochState& ts = _threads[threadId];

            u64 epoch = _globalEpoch.load(std::memory_order_relaxed);
            ts.active.store(true, std::memory_order_relaxed);

            for (;;)
            {
                ts.localEpoch.store(epoch, std::memory_order_relaxed);

                // Store → load barrier: the announcement must be visible to tryAdvanceEpoch before this thread
                // reads the global epoch again or any shared pointer. Pairs with the fence in tryAdvanceEpochImpl.
                std::atomic_thread_fence(std::memory_order_seq_cst);

                // Re-read the global epoch in case it advanced concurrently, and re-announce until it is stable.
                const u64 current = _globalEpoch.load(std::memory_order_acquire);
                if (current == epoch)
                    break;

                epoch = current;
            }
        }

        void leaveImpl(ThreadId threadId)
        {
            _threads[threadId].active.store(false, std::memory_order_release);
        }

        static void clearPointerSlotImpl(const SizeType pointerSlot)
        {}

        static void occupyPointerSlotImpl(void* ptr, const SizeType pointerSlot)
        {}

        template <typename T>
        static T* occupyPointerSlotImpl(const std::atomic<T*>& src, const SizeType pointerSlot)
        {
            return src.load(std::memory_order_acquire);
        }

        void tryAdvanceEpochImpl()
        {
            // Not const: a failed compare_exchange_strong writes the observed value back into it
            u64 current = _globalEpoch.load(std::memory_order_acquire);

            // Store → load barrier: announcements made in enterImpl must be visible before thread states are read.
            // Pairs with the fence in enterImpl.
            std::atomic_thread_fence(std::memory_order_seq_cst);

            for (SizeType i = 0; i < TDomainTraits::maxThreads; ++i)
            {
                const bool active = _threads[i].active.load(std::memory_order_acquire);
                if (!active)
                    continue;

                const u64 local = _threads[i].localEpoch.load(std::memory_order_acquire);

                // Active thread that hasn't announced the current epoch yet: cannot advance.
                // Threads that already announced it don't block, so the epoch can move while they are still inside.
                if (local != current)
                    return;
            }

            _globalEpoch.compare_exchange_strong(
                current,
                current + 1,
                std::memory_order_acq_rel,
                std::memory_order_acquire);
        }

        void retireImpl(ThreadId threadId, void* ptr, Janitor* janitor) noexcept
        {
            // The node is tagged with an epoch read after its unlink is globally visible.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            const u64 epoch = _globalEpoch.load(std::memory_order_acquire);
            auto& retireList = this->_retired[threadId];

            if (retireList.full())
            {
                // The maintenance below only runs after a push, so a full list must try to advance itself,
                // otherwise threads with full lists never move the epoch again.
                this->tryAdvanceEpoch();
                this->collect(threadId);

                // Reclamation is stalled by a lagging thread: move the whole list into an overflow block.
                if (retireList.full() && !sealRetireList(threadId))
                {
                    assert::release(false, "EBR could not allocate an overflow block, retired node is leaked");
                    return;
                }
            }

            retireList.push(typename TDomainTraits::RetiredNodeType { ptr, janitor, epoch });

            // Opportunistic maintenance.
            if ((retireList.count & 7u) == 0u)
            {
                this->tryAdvanceEpoch();
                this->collect(threadId);
            }
        }

        void collectImpl(ThreadId threadId) noexcept
        {
            const u64 global = _globalEpoch.load(std::memory_order_acquire);

            this->_retired[threadId].reclaimIf(
                [global](const typename TDomainTraits::RetiredNodeType& n) noexcept
                {
                    //Use module uint substruction to be safe in case of wrap-around(when globalEpoch reaches the max value possible)
                    const u64 age = global - n.retireEpoch;
                    return age >= 2;
                });

            // Blocks are sealed in epoch order, so stop at the first one that is still too young.
            ThreadOverflowState& overflow = _overflow[threadId];
            while (overflow.sealedHead && global - overflow.sealedHead->sealEpoch >= 2)
            {
                RetireBlockType* block = overflow.sealedHead;
                overflow.sealedHead = block->next;
                if (!overflow.sealedHead)
                    overflow.sealedTail = nullptr;
                --overflow.sealedBlockCount;

                // Every node in the block was retired no later than sealEpoch, so all of them are safe.
                block->list.reclaimIf([](const typename TDomainTraits::RetiredNodeType&) noexcept { return true; });
                recycleBlock(overflow, block);
            }
        }

        [[nodiscard]] u64 getCurrentEpoch() const noexcept
        {
            return _globalEpoch.load(std::memory_order_acquire);
        }

    private:
        bool sealRetireList(ThreadId threadId) noexcept
        {
            ThreadOverflowState& overflow = _overflow[threadId];

            RetireBlockType* block = overflow.freeBlocks;
            if (block)
            {
                overflow.freeBlocks = block->next;
                --overflow.freeBlockCount;
            }
            else
            {
                block = _allocator.template allocateObject<RetireBlockType>(LabelType{});
                if (!block)
                    return false;
            }

            auto& retireList = this->_retired[threadId];

            // The global epoch never goes back, so it is >= the retire epoch of every node in the list.
            block->next = nullptr;
            block->sealEpoch = _globalEpoch.load(std::memory_order_acquire);
            block->list = retireList;
            retireList.count = 0;

            if (overflow.sealedTail)
                overflow.sealedTail->next = block;
            else
                overflow.sealedHead = block;
            overflow.sealedTail = block;

            ++overflow.sealedBlockCount;
            overflow.maxSealedBlockCount = std::max(overflow.maxSealedBlockCount, overflow.sealedBlockCount);

            return true;
        }

        void recycleBlock(ThreadOverflowState& overflow, RetireBlockType* block) noexcept
        {
            if (overflow.freeBlockCount < TDomainTraits::maxCachedBlocksPerThread)
            {
                block->list.count = 0;
                block->next = overflow.freeBlocks;
                overflow.freeBlocks = block;
                ++overflow.freeBlockCount;
            }
            else
            {
                _allocator.deallocateObject(block);
            }
        }

        void releaseBlocks(RetireBlockType* block) noexcept
        {
            while (block)
            {
                RetireBlockType* next = block->next;
                _allocator.deallocateObject(block);
                block = next;
            }
        }
    };
}
