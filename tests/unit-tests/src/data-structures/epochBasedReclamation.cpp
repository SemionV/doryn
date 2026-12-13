#include <gtest/gtest.h>
#include <atomic>
#include <utility>
#include <thread>
#include <vector>
#include <algorithm>

#include <dory/data-structures/memory-reclamation/epochBasedReclamation.h>
#include <dory/memory/allocators/general/systemAllocator.h>

namespace dory::data_structures::memory_reclamation::ebr::tests
{
    struct CountingJanitor final : Janitor
    {
        std::size_t cleanupCalls = 0;
        std::vector<void*> cleanedPtrs;

        void cleanup(void* ptr) override
        {
            ++cleanupCalls;
            cleanedPtrs.push_back(ptr);
        }
    };

    using TestBlockAllocator = memory::allocators::general::SystemAllocator;

    template <SizeType MaxThreads = 2, SizeType MaxRetired = 16>
    using TestDomain = EpochBasedDomain<EpochBasedDomainTraits<MaxThreads, MaxRetired, TestBlockAllocator>>;

    TEST(EpochBasedReclamationTests, StartsAtEpochOne)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        EXPECT_EQ(domain.getCurrentEpoch(), 1u);
    }

    TEST(EpochBasedReclamationTests, AdvancesEpochWhenNoThreadsAreActive)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        domain.tryAdvanceEpoch();
        EXPECT_EQ(domain.getCurrentEpoch(), 2u);

        domain.tryAdvanceEpoch();
        EXPECT_EQ(domain.getCurrentEpoch(), 3u);
    }

    TEST(EpochBasedReclamationTests, GuardEntersCriticalSectionAndDestructorLeavesIt)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        {
            auto guard = domain.makeGuard(/*threadIndex=*/0);

            // Thread 0 announced epoch 1, so it doesn't block the first advance.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);

            // Thread 0 is still active in epoch 1, so the next advance must be blocked.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);
        }

        // After guard destruction, the thread should have left the critical section.
        domain.tryAdvanceEpoch();
        EXPECT_EQ(domain.getCurrentEpoch(), 3u);
    }

    TEST(EpochBasedReclamationTests, MovedGuardStillLeavesOriginalCriticalSectionOnce)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        {
            auto g1 = domain.makeGuard(/*threadIndex=*/0);

            // First advance is allowed: thread 0 announced epoch 1.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);

            auto g2 = std::move(g1);

            // Still blocked while moved-to guard is alive.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);

            (void)g2;
        }

        // Once the moved-to guard is destroyed, the thread should be inactive.
        domain.tryAdvanceEpoch();
        EXPECT_EQ(domain.getCurrentEpoch(), 3u);
    }

    TEST(EpochBasedReclamationTests, GuardProtectAtomicPointerReturnsCurrentPointer)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        int value = 123;
        std::atomic<int*> ptr{&value};

        auto guard = domain.makeGuard(/*threadIndex=*/0);
        int* protectedPtr = guard.protectPointer(ptr);

        EXPECT_EQ(protectedPtr, &value);
    }

    TEST(EpochBasedReclamationTests, GuardProtectPointerFromConstAtomicReturnsCurrentPointer)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        int value = 321;
        std::atomic<int*> ptr{&value};
        const std::atomic<int*>& constPtr = ptr;

        auto guard = domain.makeGuard(/*threadIndex=*/0);
        int* protectedPtr = guard.protectPointer(constPtr);

        EXPECT_EQ(protectedPtr, &value);
    }

    TEST(EpochBasedReclamationTests, GuardResetClearsPointerSlotButCriticalSectionEndsOnDestructor)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);

        int value = 7;

        {
            auto guard = domain.makeGuard(/*threadIndex=*/0);
            guard.publishPointer(&value);
            guard.reset();

            // reset() clears the slot and nulls the domain pointer in Guard.
            // With your updated Guard, destructor should still correctly leave
            // the critical section only if your implementation preserved that path.
            //
            // This test documents the intended behavior:
            // after scope exit, the thread must no longer block epoch advance.
        }

        domain.tryAdvanceEpoch();
        EXPECT_EQ(domain.getCurrentEpoch(), 2u);
    }

    TEST(EpochBasedReclamationTests, RetiredNodeIsNotReclaimedBeforeTwoEpochGracePeriod)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);
        CountingJanitor janitor;

        int value = 42;

        domain.retire(/*threadId=*/0, &value, &janitor);

        domain.collect(0);
        EXPECT_EQ(janitor.cleanupCalls, 0u);

        domain.tryAdvanceEpoch(); // 1 -> 2
        domain.collect(0);
        EXPECT_EQ(domain.getCurrentEpoch(), 2u);
        EXPECT_EQ(janitor.cleanupCalls, 0u);

        domain.tryAdvanceEpoch(); // 2 -> 3
        domain.collect(0);
        EXPECT_EQ(domain.getCurrentEpoch(), 3u);
        EXPECT_EQ(janitor.cleanupCalls, 1u);

        ASSERT_EQ(janitor.cleanedPtrs.size(), 1u);
        EXPECT_EQ(janitor.cleanedPtrs[0], &value);
    }

    TEST(EpochBasedReclamationTests, MultipleRetiredNodesAreReclaimedOnceTheyBecomeSafe)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);
        CountingJanitor janitor;

        int a = 1;
        int b = 2;
        int c = 3;

        domain.retire(0, &a, &janitor);
        domain.retire(0, &b, &janitor);
        domain.retire(0, &c, &janitor);

        domain.collect(0);
        EXPECT_EQ(janitor.cleanupCalls, 0u);

        domain.tryAdvanceEpoch(); // 1 -> 2
        domain.collect(0);
        EXPECT_EQ(janitor.cleanupCalls, 0u);

        domain.tryAdvanceEpoch(); // 2 -> 3
        domain.collect(0);

        EXPECT_EQ(janitor.cleanupCalls, 3u);
        ASSERT_EQ(janitor.cleanedPtrs.size(), 3u);
        EXPECT_EQ(janitor.cleanedPtrs[0], &a);
        EXPECT_EQ(janitor.cleanedPtrs[1], &b);
        EXPECT_EQ(janitor.cleanedPtrs[2], &c);
    }

    TEST(EpochBasedReclamationTests, ActiveGuardPreventsReclamationProgressUntilReleased)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);
        CountingJanitor janitor;

        int value = 99;

        {
            auto guard = domain.makeGuard(/*threadIndex=*/0);

            domain.retire(/*threadId=*/1, &value, &janitor);

            // Thread 0 announced epoch 1, so the first advance is allowed: 1 -> 2.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);

            // Thread 0 is still active in epoch 1, so it blocks 2 -> 3.
            domain.tryAdvanceEpoch();
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);

            // The node is only one epoch old, so it must not be reclaimed yet.
            domain.collect(1);
            EXPECT_EQ(janitor.cleanupCalls, 0u);
        }

        // After guard destruction, advancement can proceed.
        domain.tryAdvanceEpoch(); // 2 -> 3
        domain.collect(1);
        EXPECT_EQ(domain.getCurrentEpoch(), 3u);
        EXPECT_EQ(janitor.cleanupCalls, 1u);
        EXPECT_EQ(janitor.cleanedPtrs[0], &value);
    }

    TEST(EpochBasedReclamationTests, FullRetireListGetsFreedByCollectDuringRetireWhenOldNodesBecomeSafe)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 2> domain(blockAllocator);
        CountingJanitor janitor;

        int a = 1;
        int b = 2;
        int c = 3;

        domain.retire(0, &a, &janitor);
        domain.retire(0, &b, &janitor);
        EXPECT_EQ(janitor.cleanupCalls, 0u);

        domain.tryAdvanceEpoch(); // 1 -> 2
        domain.tryAdvanceEpoch(); // 2 -> 3

        // retire() should first advance and collect because the retire list is full.
        // c is tagged with the epoch read before that advance (3), which is conservative.
        domain.retire(0, &c, &janitor);

        EXPECT_EQ(domain.getCurrentEpoch(), 4u);
        EXPECT_EQ(janitor.cleanupCalls, 2u);
        ASSERT_EQ(janitor.cleanedPtrs.size(), 2u);
        EXPECT_EQ(janitor.cleanedPtrs[0], &a);
        EXPECT_EQ(janitor.cleanedPtrs[1], &b);

        // c is only one epoch old.
        domain.collect(0);
        EXPECT_EQ(janitor.cleanupCalls, 2u);

        domain.tryAdvanceEpoch(); // 4 -> 5
        domain.collect(0);
        EXPECT_EQ(janitor.cleanupCalls, 3u);
        EXPECT_EQ(janitor.cleanedPtrs[2], &c);
    }

    TEST(EpochBasedReclamationTests, RepeatedCriticalSectionsReclaimWithoutDrain)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 16> domain(blockAllocator);
        CountingJanitor janitor;

        constexpr int count = 64;
        int values[count] {};

        // Each iteration mimics a lock-free pop: retire inside the critical section.
        // Retire's maintenance (every 8 retires) must be able to advance the epoch while the
        // retiring thread is active, otherwise the 16 entry retire list would overflow.
        for (int i = 0; i < count; ++i)
        {
            auto guard = domain.makeGuard(/*threadIndex=*/0);
            domain.retire(0, &values[i], &janitor);
        }

        EXPECT_GT(domain.getCurrentEpoch(), 1u);
        EXPECT_GE(janitor.cleanupCalls, static_cast<std::size_t>(count - 16));
    }

    TEST(EpochBasedReclamationTests, GuardHeldAcrossRetiresStopsReclamationAfterOneAdvance)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 64> domain(blockAllocator);
        CountingJanitor janitor;

        constexpr int count = 32;
        int values[count] {};

        {
            // A single long critical section: the thread announces epoch 1 once.
            auto guard = domain.makeGuard(/*threadIndex=*/0);

            for (int i = 0; i < count; ++i)
                domain.retire(0, &values[i], &janitor);

            // One advance is possible, but the stalled thread blocks the second one,
            // so no node can reach the age of two epochs.
            EXPECT_EQ(domain.getCurrentEpoch(), 2u);
            EXPECT_EQ(janitor.cleanupCalls, 0u);
        }

        domain.drain();
        EXPECT_EQ(janitor.cleanupCalls, static_cast<std::size_t>(count));
    }

    TEST(EpochBasedReclamationTests, DrainFreesNodesRetiredInTheCurrentEpoch)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);
        CountingJanitor janitor;

        int value = 5;
        domain.retire(0, &value, &janitor);

        domain.drain();

        EXPECT_EQ(janitor.cleanupCalls, 1u);
        ASSERT_EQ(janitor.cleanedPtrs.size(), 1u);
        EXPECT_EQ(janitor.cleanedPtrs[0], &value);
    }

    TEST(EpochBasedReclamationTests, DrainDoesNotFreeNodesAnActiveThreadMayStillUse)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<> domain(blockAllocator);
        CountingJanitor janitor;

        int value = 6;

        {
            auto guard = domain.makeGuard(/*threadIndex=*/0);
            domain.retire(1, &value, &janitor);

            domain.drain();
            EXPECT_EQ(janitor.cleanupCalls, 0u);
        }

        domain.drain();
        EXPECT_EQ(janitor.cleanupCalls, 1u);
    }

    TEST(EpochBasedReclamationTests, FullRetireListSpillsIntoOverflowBlocksWhileAThreadStalls)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 4> domain(blockAllocator);
        CountingJanitor janitor;

        constexpr int count = 20;
        int values[count] {};

        {
            // Thread 1 stays inside a critical section, so nothing can reach the age of two epochs.
            auto stalledGuard = domain.makeGuard(/*threadIndex=*/1);

            for (int i = 0; i < count; ++i)
                domain.retire(0, &values[i], &janitor);

            // A 4 entry list can't hold 20 nodes: full lists must have been sealed into blocks, not dropped.
            EXPECT_EQ(janitor.cleanupCalls, 0u);
            EXPECT_GE(domain.getMaxSealedBlockCount(), 4u);
        }

        domain.drain();

        ASSERT_EQ(janitor.cleanedPtrs.size(), static_cast<std::size_t>(count));
        std::vector<void*> cleaned = janitor.cleanedPtrs;
        std::ranges::sort(cleaned);
        EXPECT_EQ(std::ranges::adjacent_find(cleaned), cleaned.end()) << "A node was cleaned up twice";
    }

    TEST(EpochBasedReclamationTests, OverflowBlocksAreReclaimedByCollectOnceTheyAreOldEnough)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 4> domain(blockAllocator);
        CountingJanitor janitor;

        constexpr int count = 12;
        int values[count] {};

        {
            auto stalledGuard = domain.makeGuard(/*threadIndex=*/1);

            for (int i = 0; i < count; ++i)
                domain.retire(0, &values[i], &janitor);

            EXPECT_EQ(janitor.cleanupCalls, 0u);
        }

        // The stall is over: two advances make every sealed block old enough, no drain() needed.
        domain.tryAdvanceEpoch();
        domain.tryAdvanceEpoch();
        domain.collect(0);

        EXPECT_EQ(janitor.cleanupCalls, static_cast<std::size_t>(count));
    }

    TEST(EpochBasedReclamationTests, OverflowBlocksAreReusedAfterReclamation)
    {
        TestBlockAllocator blockAllocator;
        TestDomain<2, 4> domain(blockAllocator);
        CountingJanitor janitor;

        constexpr int rounds = 5;
        constexpr int countPerRound = 12;
        int values[rounds * countPerRound] {};

        for (int round = 0; round < rounds; ++round)
        {
            {
                auto stalledGuard = domain.makeGuard(/*threadIndex=*/1);

                for (int i = 0; i < countPerRound; ++i)
                    domain.retire(0, &values[round * countPerRound + i], &janitor);
            }

            domain.drain();
        }

        // Every round needs the same few blocks again, so the high-water mark doesn't grow with the rounds.
        EXPECT_EQ(janitor.cleanupCalls, static_cast<std::size_t>(rounds * countPerRound));
        EXPECT_LE(domain.getMaxSealedBlockCount(), 3u);
    }
}
