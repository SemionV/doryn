#include <gtest/gtest.h>
#include <atomic>
#include <thread>
#include <vector>

#include <dory/data-structures/memory-reclamation/hazardPointers.h>
#include <allocatorBuilder.h>
#include <dory/types.h>

#include <dory/data-structures/memory-reclamation/retireList.h>

namespace dory::data_structures::memory_reclamation::hazard_pointers::tests
{
    struct TestNode
    {
        int value = 0;
    };

    class RecordingJanitor final : public Janitor
    {
    public:
        std::vector<void*> cleaned;

        void cleanup(void* ptr) noexcept override
        {
            cleaned.push_back(ptr);
        }
    };

    struct PoisonableNode
    {
        static constexpr int alive = 1;
        static constexpr int poisoned = -1;

        std::atomic<int> state { alive };
    };

    // Poisons instead of freeing, so a use-after-reclaim is detected without crashing.
    class PoisoningJanitor final : public Janitor
    {
    public:
        std::vector<PoisonableNode*> reclaimed;

        void cleanup(void* ptr) noexcept override
        {
            auto* node = static_cast<PoisonableNode*>(ptr);
            node->state.store(PoisonableNode::poisoned, std::memory_order_relaxed);
            reclaimed.push_back(node);
        }
    };

    template <typename T>
    static bool containsPtr(const std::vector<void*>& cleaned, T* ptr)
    {
        for (void* p : cleaned)
        {
            if (p == static_cast<void*>(ptr))
                return true;
        }
        return false;
    }

    template<SizeType MaxThreads, SizeType PointerSlotsPerThread, SizeType MaxRetiredPerThread>
    using DomainType = HazardPointersDomain<HazardPointersDomainTraits<MaxThreads, PointerSlotsPerThread, MaxRetiredPerThread>>;

    // ------------------------------------------------------------
    // Guard behavior
    // ------------------------------------------------------------

    TEST(HazardPointersTest, GuardProtectRawMarksHazardAndResetClearsIt)
    {
        DomainType<2, 2, 8> domain;

        TestNode node { 42 };

        {
            auto guard = domain.makeGuard(0, 0);
            guard.publishPointer(&node);

            EXPECT_TRUE(domain.isHazard(&node));
        }

        EXPECT_FALSE(domain.isHazard(&node));
    }

    TEST(HazardPointersTest, GuardMoveTransfersOwnershipOfHazardSlot)
    {
        DomainType<2, 2, 8> domain;
        TestNode node { 7 };

        {
            auto guard1 = domain.makeGuard(0, 0);
            guard1.publishPointer(&node);

            EXPECT_TRUE(domain.isHazard(&node));

            auto guard2 = std::move(guard1);

            // Still protected because guard2 owns the slot now.
            EXPECT_TRUE(domain.isHazard(&node));

            guard2.reset();
            EXPECT_FALSE(domain.isHazard(&node));
        }

        EXPECT_FALSE(domain.isHazard(&node));
    }

    TEST(HazardPointersTest, GetProtectedReturnsStablePointerAndPublishesHazard)
    {
        DomainType<2, 2, 8> domain;

        TestNode node { 123 };
        std::atomic<TestNode*> src { &node };

        auto guard = domain.makeGuard(0, 1);
        TestNode* protectedPtr = guard.protectPointer(src);

        EXPECT_EQ(protectedPtr, &node);
        EXPECT_TRUE(domain.isHazard(&node));

        guard.reset();
        EXPECT_FALSE(domain.isHazard(&node));
    }

    TEST(HazardPointersTest, ProtectPointerFromConstAtomicPublishesHazard)
    {
        DomainType<2, 2, 8> domain;

        TestNode node { 5 };
        std::atomic<TestNode*> src { &node };
        const std::atomic<TestNode*>& constSrc = src;

        auto guard = domain.makeGuard(0, 0);
        TestNode* protectedPtr = guard.protectPointer(constSrc);

        // A const atomic source must bind to the validating protectPointer overload.
        EXPECT_EQ(protectedPtr, &node);
        EXPECT_TRUE(domain.isHazard(&node));
    }

    TEST(HazardPointersTest, ProtectPointerFromNullAtomicReturnsNullAndPublishesNoHazard)
    {
        DomainType<2, 2, 8> domain;

        TestNode node { 3 };
        std::atomic<TestNode*> src { nullptr };

        auto guard = domain.makeGuard(0, 0);
        guard.publishPointer(&node);

        // Protecting from a null source replaces the previous hazard in the same slot.
        TestNode* protectedPtr = guard.protectPointer(src);

        EXPECT_EQ(protectedPtr, nullptr);
        EXPECT_FALSE(domain.isHazard(&node));
    }

    TEST(HazardPointersTest, ProtectedPointerIsNeverReclaimedWhileInUse)
    {
        constexpr int readerCount = 3;
        constexpr int replacements = 20000;

        PoisoningJanitor janitor;
        std::atomic<PoisonableNode*> src { new PoisonableNode() };
        std::atomic<bool> stop { false };
        std::atomic<int> poisonedReads { 0 };

        {
            DomainType<readerCount + 1, 1, 64> domain;

            std::vector<std::thread> readers;
            readers.reserve(readerCount);

            for (int r = 0; r < readerCount; ++r)
            {
                readers.emplace_back([&, r]
                {
                    auto guard = domain.makeGuard(static_cast<ThreadId>(r + 1), 0);

                    while (!stop.load(std::memory_order_acquire))
                    {
                        PoisonableNode* node = guard.protectPointer(src);
                        if (node->state.load(std::memory_order_relaxed) != PoisonableNode::alive)
                            poisonedReads.fetch_add(1, std::memory_order_relaxed);
                    }
                });
            }

            // Thread 0 keeps replacing the shared node and retiring the old one.
            for (int i = 0; i < replacements; ++i)
            {
                PoisonableNode* old = src.exchange(new PoisonableNode(), std::memory_order_acq_rel);
                domain.retire(0, old, &janitor);
            }

            stop.store(true, std::memory_order_release);

            for (auto& t : readers)
                t.join();
        }

        EXPECT_EQ(poisonedReads.load(), 0);
        EXPECT_GT(janitor.reclaimed.size(), 0u);

        for (PoisonableNode* node : janitor.reclaimed)
            delete node;

        delete src.load();
    }

    // ------------------------------------------------------------
    // Retire / scan behavior
    // ------------------------------------------------------------

    TEST(HazardPointersTest, RetireThenScanReclaimsUnprotectedNode)
    {
        DomainType<2, 2, 8> domain;
        RecordingJanitor janitor;
        TestNode node { 1 };

        domain.retire(0, &node, &janitor);

        EXPECT_TRUE(janitor.cleaned.empty());

        domain.collect(0);

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }

    TEST(HazardPointersTest, ScanDoesNotReclaimProtectedNodeUntilHazardIsCleared)
    {
        DomainType<2, 2, 8> domain;
        RecordingJanitor janitor;
        TestNode node { 5 };

        {
            auto guard = domain.makeGuard(0, 0);
            guard.publishPointer(&node);

            domain.retire(0, &node, &janitor);
            domain.collect(0);

            EXPECT_TRUE(janitor.cleaned.empty());
            EXPECT_TRUE(domain.isHazard(&node));
        }

        EXPECT_FALSE(domain.isHazard(&node));

        domain.collect(0);

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }

    TEST(HazardPointersTest, ScanRemovesRetiredNodeWithNullJanitorWithoutCrashing)
    {
        DomainType<2, 2, 8> domain;
        TestNode node { 9 };

        domain.retire(0, &node, nullptr);

        EXPECT_NO_THROW(domain.collect(0));

        // Re-scanning should remain harmless and should not resurrect anything.
        EXPECT_NO_THROW(domain.collect(0));
    }

    TEST(HazardPointersTest, ScanRemovesNodesWithNullJanitorSoTheyDoNotFillTheRetireList)
    {
        DomainType<2, 2, 8> domain;
        RecordingJanitor janitor;

        TestNode nodes[8];
        for (TestNode& node : nodes)
            domain.retire(0, &node, nullptr);

        domain.collect(0);

        // If the null-janitor nodes stayed in the list, it would still be full and this node would be dropped.
        TestNode node { 10 };
        domain.retire(0, &node, &janitor);
        domain.collect(0);

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }

    TEST(HazardPointersTest, ScanAllReclaimsAcrossAllRetireLists)
    {
        DomainType<3, 2, 8> domain;
        RecordingJanitor janitorA;
        RecordingJanitor janitorB;

        TestNode a { 11 };
        TestNode b { 22 };

        domain.retire(0, &a, &janitorA);
        domain.retire(2, &b, &janitorB);

        domain.collectAll();

        ASSERT_EQ(janitorA.cleaned.size(), 1u);
        ASSERT_EQ(janitorB.cleaned.size(), 1u);
        EXPECT_EQ(janitorA.cleaned[0], &a);
        EXPECT_EQ(janitorB.cleaned[0], &b);
    }

    TEST(HazardPointersTest, HazardInAnotherThreadStillPreventsReclamation)
    {
        DomainType<2, 2, 8> domain;
        RecordingJanitor janitor;
        TestNode node { 88 };

        auto otherThreadGuard = domain.makeGuard(1, 1);
        otherThreadGuard.publishPointer(&node);

        domain.retire(0, &node, &janitor);
        domain.collect(0);

        EXPECT_TRUE(janitor.cleaned.empty());

        otherThreadGuard.reset();
        domain.collect(0);

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }

    // ------------------------------------------------------------
    // Batch / repeated retirement behavior
    // ------------------------------------------------------------

    TEST(HazardPointersTest, ScanReclaimsOnlyUnprotectedSubset)
    {
        DomainType<2, 2, 16> domain;
        RecordingJanitor janitor;

        TestNode n1 { 1 };
        TestNode n2 { 2 };
        TestNode n3 { 3 };

        auto guard = domain.makeGuard(0, 0);
        guard.publishPointer(&n2);

        domain.retire(0, &n1, &janitor);
        domain.retire(0, &n2, &janitor);
        domain.retire(0, &n3, &janitor);

        domain.collect(0);

        EXPECT_EQ(janitor.cleaned.size(), 2u);
        EXPECT_TRUE(containsPtr(janitor.cleaned, &n1));
        EXPECT_TRUE(containsPtr(janitor.cleaned, &n3));
        EXPECT_FALSE(containsPtr(janitor.cleaned, &n2));

        guard.reset();
        domain.collect(0);

        EXPECT_EQ(janitor.cleaned.size(), 3u);
        EXPECT_TRUE(containsPtr(janitor.cleaned, &n2));
    }

    TEST(HazardPointersTest, OpportunisticScanOn16thRetireCanReclaimOlderEntries)
    {
        DomainType<1, 2, 32> domain;
        RecordingJanitor janitor;

        TestNode nodes[16];

        for (int i = 0; i < 16; ++i)
        {
            nodes[i].value = i;
            domain.retire(0, &nodes[i], &janitor);
        }

        // On the 16th insert, retire() triggers a scan because (count & 15) == 0.
        EXPECT_EQ(janitor.cleaned.size(), 16u);

        for (int i = 0; i < 16; ++i)
        {
            EXPECT_TRUE(containsPtr(janitor.cleaned, &nodes[i]));
        }
    }

    // ------------------------------------------------------------
    // Destructor / drain behavior
    // ------------------------------------------------------------

    TEST(HazardPointersTest, DomainDestructorDrainsAndReclaimsUnprotectedNodes)
    {
        RecordingJanitor janitor;
        TestNode node { 77 };

        {
            DomainType<2, 2, 8> domain;
            domain.retire(0, &node, &janitor);

            EXPECT_TRUE(janitor.cleaned.empty());
        }

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }

    TEST(HazardPointersTest, DrainDoesNotReclaimStillProtectedNodes)
    {
        RecordingJanitor janitor;
        TestNode node { 101 };

        {
            DomainType<2, 2, 8> domain;
            auto guard = domain.makeGuard(0, 0);
            guard.publishPointer(&node);

            domain.retire(1, &node, &janitor);
            domain.drain();

            EXPECT_TRUE(janitor.cleaned.empty());

            guard.reset();
            domain.drain();
        }

        ASSERT_EQ(janitor.cleaned.size(), 1u);
        EXPECT_EQ(janitor.cleaned[0], &node);
    }
}