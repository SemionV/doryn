#include <barrier>
#include <gtest/gtest.h>
#include <thread>
#include <utility>

#include <dory/data-structures/containers/lockfree/stack.h>
#include <dory/memory/allocators/general/systemAllocator.h>
#include <dory/data-structures/memory-reclamation/retireList.h>
#include <dory/data-structures/memory-reclamation/hazardPointers.h>
#include <dory/data-structures/memory-reclamation/epochBasedReclamation.h>

namespace dory::data_structures::containers::lockfree::tests
{
    using TestAllocator = memory::allocators::general::SystemAllocator;
    using HazardPointerDomainType = memory_reclamation::hazard_pointers::HazardPointersDomain<memory_reclamation::hazard_pointers::HazardPointersDomainTraits<8, 2, 128>>;
    using EpochBasedDomainType = memory_reclamation::ebr::EpochBasedDomain<memory_reclamation::ebr::EpochBasedDomainTraits<8, 128, TestAllocator>>;

    // Only the EBR domain needs an allocator, for its overflow blocks
    template <typename TDomain>
    TDomain makeDomain(TestAllocator& blockAllocator)
    {
        if constexpr (std::is_same_v<TDomain, EpochBasedDomainType>)
            return TDomain(blockAllocator);
        else
            return TDomain();
    }

    template <typename TDomain, typename T>
    using Stack = TreiberStack<T, TDomain, TestAllocator>;

    // ---------------------------------------------------------------------
    // Every test runs once per memory reclamation domain
    // ---------------------------------------------------------------------

    using ReclamationDomains = ::testing::Types<HazardPointerDomainType, EpochBasedDomainType>;

    struct ReclamationDomainNames
    {
        template <typename TDomain>
        static std::string GetName(int)
        {
            if constexpr (std::is_same_v<TDomain, HazardPointerDomainType>)
                return "HazardPointers";
            else
                return "EpochBased";
        }
    };

    // Fails the test if any assert fires while it runs, for example when a retire list overflows and a node is
    // leaked. Asserts are only reported when a handler is installed, so without this an overflow would go unnoticed.
    class AssertCountingTest: public ::testing::Test
    {
    private:
        static inline std::atomic<int> _failedAsserts { 0 };
        static inline std::atomic<const char*> _firstMessage { nullptr };

        assert::AssertBase::AssertFailureHandlerType _previousDebugHandler;
        assert::AssertBase::AssertFailureHandlerType _previousInHouseHandler;
        assert::AssertBase::AssertFailureHandlerType _previousReleaseHandler;

        static void onAssert(const char* message)
        {
            const char* expected = nullptr;
            _firstMessage.compare_exchange_strong(expected, message);
            _failedAsserts.fetch_add(1, std::memory_order_relaxed);
        }

    protected:
        void SetUp() override
        {
            _failedAsserts = 0;
            _firstMessage = nullptr;

            _previousDebugHandler = std::exchange(assert::DebugAssert::assertFailureHandler, &onAssert);
            _previousInHouseHandler = std::exchange(assert::InHouseAssert::assertFailureHandler, &onAssert);
            _previousReleaseHandler = std::exchange(assert::Assert::assertFailureHandler, &onAssert);
        }

        void TearDown() override
        {
            assert::DebugAssert::assertFailureHandler = std::move(_previousDebugHandler);
            assert::InHouseAssert::assertFailureHandler = std::move(_previousInHouseHandler);
            assert::Assert::assertFailureHandler = std::move(_previousReleaseHandler);

            const char* message = _firstMessage.load();
            EXPECT_EQ(_failedAsserts.load(), 0) << "First failed assert: " << (message ? message : "");
        }
    };

    template <typename TDomain>
    class TreiberStackTest: public AssertCountingTest
    {};

    template <typename TDomain>
    class TreiberStackPayloadTest: public AssertCountingTest
    {};

    template <typename TDomain>
    class TreiberStackStressTest: public AssertCountingTest
    {};

    TYPED_TEST_SUITE(TreiberStackTest, ReclamationDomains, ReclamationDomainNames);
    TYPED_TEST_SUITE(TreiberStackPayloadTest, ReclamationDomains, ReclamationDomainNames);
    TYPED_TEST_SUITE(TreiberStackStressTest, ReclamationDomains, ReclamationDomainNames);

    // ---------------------------------------------------------------------
    // Tests
    // ---------------------------------------------------------------------

    TYPED_TEST(TreiberStackTest, NewStackIsEmpty)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, PopOnEmptyStackReturnsNullopt)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        auto result = stack.pop(static_cast<ThreadId>(0));

        EXPECT_FALSE(result.has_value());
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, PushThenPopSingleElement)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        stack.push(42);

        EXPECT_FALSE(stack.empty());

        auto result = stack.pop(static_cast<ThreadId>(0));

        ASSERT_TRUE(result.has_value());
        EXPECT_EQ(*result, 42);
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, PopFollowsLifoOrder)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        stack.push(1);
        stack.push(2);
        stack.push(3);

        auto a = stack.pop(static_cast<ThreadId>(0));
        auto b = stack.pop(static_cast<ThreadId>(0));
        auto c = stack.pop(static_cast<ThreadId>(0));
        auto d = stack.pop(static_cast<ThreadId>(0));

        ASSERT_TRUE(a.has_value());
        ASSERT_TRUE(b.has_value());
        ASSERT_TRUE(c.has_value());

        EXPECT_EQ(*a, 3);
        EXPECT_EQ(*b, 2);
        EXPECT_EQ(*c, 1);
        EXPECT_FALSE(d.has_value());
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, InterleavedPushAndPopWorksCorrectly)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        stack.push(10);
        stack.push(20);

        auto a = stack.pop(static_cast<ThreadId>(0));
        ASSERT_TRUE(a.has_value());
        EXPECT_EQ(*a, 20);

        stack.push(30);

        auto b = stack.pop(static_cast<ThreadId>(0));
        auto c = stack.pop(static_cast<ThreadId>(0));
        auto d = stack.pop(static_cast<ThreadId>(0));

        ASSERT_TRUE(b.has_value());
        ASSERT_TRUE(c.has_value());

        EXPECT_EQ(*b, 30);
        EXPECT_EQ(*c, 10);
        EXPECT_FALSE(d.has_value());
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, SupportsMoveOnlyTypes)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, std::unique_ptr<int>> stack(domain, allocator);

        stack.push(std::make_unique<int>(1337));

        auto result = stack.pop(static_cast<ThreadId>(0));

        ASSERT_TRUE(result.has_value());
        ASSERT_TRUE(*result);
        EXPECT_EQ(**result, 1337);
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, MultipleProducersSingleConsumerAllValuesAreRecovered)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int producerCount = 4;
        constexpr int itemsPerProducer = 1000;
        constexpr int totalItems = producerCount * itemsPerProducer;

        std::barrier startBarrier(producerCount + 1);
        std::vector<std::thread> producers;
        producers.reserve(producerCount);

        for (int p = 0; p < producerCount; ++p)
        {
            producers.emplace_back([&, p]
            {
                startBarrier.arrive_and_wait();

                const int base = p * itemsPerProducer;
                for (int i = 0; i < itemsPerProducer; ++i)
                    stack.push(base + i);
            });
        }

        startBarrier.arrive_and_wait();

        for (auto& t : producers)
            t.join();

        std::vector<int> popped;
        popped.reserve(totalItems);

        for (;;)
        {
            auto value = stack.pop(static_cast<ThreadId>(0));
            if (!value.has_value())
                break;

            popped.push_back(*value);
        }

        ASSERT_EQ(static_cast<int>(popped.size()), totalItems);

        std::ranges::sort(popped);
        for (int i = 0; i < totalItems; ++i)
            EXPECT_EQ(popped[i], i);

        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackTest, MultipleProducersMultipleConsumersRecoverEveryValueExactlyOnce)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int producerCount = 4;
        constexpr int consumerCount = 4;
        constexpr int itemsPerProducer = 2000;
        constexpr int totalItems = producerCount * itemsPerProducer;

        std::barrier startBarrier(producerCount + consumerCount);
        std::atomic<int> consumedCount { 0 };

        std::vector<std::thread> producers;
        std::vector<std::thread> consumers;
        producers.reserve(producerCount);
        consumers.reserve(consumerCount);

        std::vector<std::vector<int>> consumed(consumerCount);

        for (int p = 0; p < producerCount; ++p)
        {
            producers.emplace_back([&, p]
            {
                startBarrier.arrive_and_wait();

                const int base = p * itemsPerProducer;
                const auto tid = static_cast<ThreadId>(p);

                for (int i = 0; i < itemsPerProducer; ++i)
                    stack.push(base + i);

                (void)tid; // push() does not use thread id
            });
        }

        for (int c = 0; c < consumerCount; ++c)
        {
            consumers.emplace_back([&, c]
            {
                const auto tid = static_cast<ThreadId>(producerCount + c);
                startBarrier.arrive_and_wait();

                auto& local = consumed[c];
                local.reserve(totalItems / consumerCount + 16);

                while (consumedCount.load(std::memory_order_acquire) < totalItems)
                {
                    auto value = stack.pop(tid);
                    if (!value.has_value())
                    {
                        std::this_thread::yield();
                        continue;
                    }

                    const int prev = consumedCount.fetch_add(1, std::memory_order_acq_rel);
                    if (prev < totalItems)
                        local.push_back(*value);
                }
            });
        }

        for (auto& t : producers)
            t.join();

        for (auto& t : consumers)
            t.join();

        std::vector<int> allValues;
        allValues.reserve(totalItems);

        for (auto& local : consumed)
        {
            allValues.insert(allValues.end(), local.begin(), local.end());
        }

        ASSERT_EQ(static_cast<int>(allValues.size()), totalItems);

        std::ranges::sort(allValues);
        for (int i = 0; i < totalItems; ++i)
            EXPECT_EQ(allValues[i], i);

        EXPECT_TRUE(stack.empty());
    }

    // ---------------------------------------------------------------------
    // Payload types
    // ---------------------------------------------------------------------

    struct LargePayload
    {
        int id {};
        std::array<std::uint64_t, 128> words {};
        std::string name;

        LargePayload() = default;

        explicit LargePayload(int value) :
            id(value),
            name("payload-" + std::to_string(value))
        {
            for (std::size_t i = 0; i < words.size(); ++i)
                words[i] = static_cast<std::uint64_t>(value) * 1000ull + i;
        }

        [[nodiscard]] bool isValid() const noexcept
        {
            if (name != "payload-" + std::to_string(id))
                return false;

            for (std::size_t i = 0; i < words.size(); ++i)
            {
                if (words[i] != static_cast<std::uint64_t>(id) * 1000ull + i)
                    return false;
            }

            return true;
        }
    };

    struct MoveOnlyPayload
    {
        std::unique_ptr<int> value;
        std::unique_ptr<std::string> text;

        explicit MoveOnlyPayload(int v) :
            value(std::make_unique<int>(v)),
            text(std::make_unique<std::string>("value-" + std::to_string(v)))
        {}

        MoveOnlyPayload(MoveOnlyPayload&&) noexcept = default;
        MoveOnlyPayload& operator=(MoveOnlyPayload&&) noexcept = default;

        MoveOnlyPayload(const MoveOnlyPayload&) = delete;
        MoveOnlyPayload& operator=(const MoveOnlyPayload&) = delete;
    };

    struct LifetimeTrackedPayload
    {
        static inline std::atomic<int> ctorCount { 0 };
        static inline std::atomic<int> dtorCount { 0 };
        static inline std::atomic<int> moveCount { 0 };

        int value {};

        explicit LifetimeTrackedPayload(int v) :
            value(v)
        {
            ctorCount.fetch_add(1, std::memory_order_relaxed);
        }

        LifetimeTrackedPayload(LifetimeTrackedPayload&& other) noexcept :
            value(other.value)
        {
            moveCount.fetch_add(1, std::memory_order_relaxed);
        }

        LifetimeTrackedPayload& operator=(LifetimeTrackedPayload&& other) noexcept
        {
            value = other.value;
            moveCount.fetch_add(1, std::memory_order_relaxed);
            return *this;
        }

        LifetimeTrackedPayload(const LifetimeTrackedPayload&) = delete;
        LifetimeTrackedPayload& operator=(const LifetimeTrackedPayload&) = delete;

        ~LifetimeTrackedPayload()
        {
            dtorCount.fetch_add(1, std::memory_order_relaxed);
        }

        static void resetCounters() noexcept
        {
            ctorCount.store(0, std::memory_order_relaxed);
            dtorCount.store(0, std::memory_order_relaxed);
            moveCount.store(0, std::memory_order_relaxed);
        }
    };

    struct LiveTrackedPayload
    {
        static inline std::atomic<int> liveCount { 0 };

        int value {};

        explicit LiveTrackedPayload(int v) :
            value(v)
        {
            liveCount.fetch_add(1, std::memory_order_relaxed);
        }

        LiveTrackedPayload(LiveTrackedPayload&& other) noexcept :
            value(other.value)
        {
            liveCount.fetch_add(1, std::memory_order_relaxed);
        }

        LiveTrackedPayload& operator=(LiveTrackedPayload&& other) noexcept
        {
            value = other.value;
            return *this;
        }

        LiveTrackedPayload(const LiveTrackedPayload&) = delete;
        LiveTrackedPayload& operator=(const LiveTrackedPayload&) = delete;

        ~LiveTrackedPayload()
        {
            liveCount.fetch_sub(1, std::memory_order_relaxed);
        }

        static void reset() noexcept
        {
            liveCount.store(0, std::memory_order_relaxed);
        }
    };

    // ---------------------------------------------------------------------
    // Payload tests
    // ---------------------------------------------------------------------

    TYPED_TEST(TreiberStackPayloadTest, LargePayloadRoundTripsWithoutCorruption)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, LargePayload> stack(domain, allocator);

        for (int i = 0; i < 100; ++i)
            stack.push(LargePayload{i});

        for (int expected = 99; expected >= 0; --expected)
        {
            auto result = stack.pop(static_cast<ThreadId>(0));
            ASSERT_TRUE(result.has_value());
            EXPECT_EQ(result->id, expected);
            EXPECT_TRUE(result->isValid());
        }

        EXPECT_FALSE(stack.pop(static_cast<ThreadId>(0)).has_value());
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackPayloadTest, MoveOnlyPayloadRoundTripsCorrectly)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, MoveOnlyPayload> stack(domain, allocator);

        stack.push(MoveOnlyPayload{7});
        stack.push(MoveOnlyPayload{11});

        auto a = stack.pop(static_cast<ThreadId>(0));
        auto b = stack.pop(static_cast<ThreadId>(0));

        ASSERT_TRUE(a.has_value());
        ASSERT_TRUE(b.has_value());

        ASSERT_TRUE(a->value);
        ASSERT_TRUE(a->text);
        ASSERT_TRUE(b->value);
        ASSERT_TRUE(b->text);

        EXPECT_EQ(*a->value, 11);
        EXPECT_EQ(*a->text, "value-11");
        EXPECT_EQ(*b->value, 7);
        EXPECT_EQ(*b->text, "value-7");

        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackPayloadTest, NoPayloadInstancesRemainAfterDrain)
    {
        LiveTrackedPayload::reset();

        {
            TestAllocator blockAllocator;
            TypeParam domain = makeDomain<TypeParam>(blockAllocator);
            TestAllocator allocator;
            Stack<TypeParam, LiveTrackedPayload> stack(domain, allocator);

            constexpr int count = 100;

            for (int i = 0; i < count; ++i)
                stack.push(LiveTrackedPayload{i});

            for (int i = 0; i < count; ++i)
            {
                auto result = stack.pop(static_cast<ThreadId>(0));
                ASSERT_TRUE(result.has_value());
                EXPECT_EQ(result->value, count - 1 - i);
            }

            EXPECT_TRUE(stack.empty());
        }

        EXPECT_EQ(LiveTrackedPayload::liveCount.load(std::memory_order_relaxed), 0);
    }

    TYPED_TEST(TreiberStackPayloadTest, LargePayloadConcurrentProducerConsumerIntegrity)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, LargePayload> stack(domain, allocator);

        constexpr int producerCount = 4;
        constexpr int consumerCount = 4;
        constexpr int itemsPerProducer = 500;
        constexpr int totalItems = producerCount * itemsPerProducer;

        std::atomic<int> produced { 0 };
        std::atomic<int> consumed { 0 };

        std::vector<std::thread> producers;
        std::vector<std::thread> consumers;
        std::vector<std::vector<int>> results(consumerCount);

        producers.reserve(producerCount);
        consumers.reserve(consumerCount);

        for (int p = 0; p < producerCount; ++p)
        {
            producers.emplace_back([&, p]
            {
                for (int i = 0; i < itemsPerProducer; ++i)
                {
                    int id = p * itemsPerProducer + i;
                    stack.push(LargePayload{id});
                    produced.fetch_add(1, std::memory_order_release);
                }
            });
        }

        for (int c = 0; c < consumerCount; ++c)
        {
            consumers.emplace_back([&, c]
            {
                auto& local = results[c];

                for (;;)
                {
                    int alreadyConsumed = consumed.load(std::memory_order_acquire);
                    if (alreadyConsumed >= totalItems &&
                        produced.load(std::memory_order_acquire) >= totalItems)
                    {
                        break;
                    }

                    auto value = stack.pop(static_cast<ThreadId>(c));
                    if (!value.has_value())
                    {
                        std::this_thread::yield();
                        continue;
                    }

                    ASSERT_TRUE(value->isValid());
                    local.push_back(value->id);
                    consumed.fetch_add(1, std::memory_order_release);
                }
            });
        }

        for (auto& t : producers)
            t.join();

        while (consumed.load(std::memory_order_acquire) < totalItems)
            std::this_thread::yield();

        for (auto& t : consumers)
            t.join();

        std::vector<int> all;
        all.reserve(totalItems);

        for (auto& local : results)
            all.insert(all.end(), local.begin(), local.end());

        ASSERT_EQ(static_cast<int>(all.size()), totalItems);

        std::ranges::sort(all);
        for (int i = 0; i < totalItems; ++i)
            EXPECT_EQ(all[i], i);

        EXPECT_TRUE(stack.empty());
    }

    // ---------------------------------------------------------------------
    // Stress tests
    // ---------------------------------------------------------------------

    TYPED_TEST(TreiberStackStressTest, HighContentionBalancedPushPop)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int threadCount = 8;
        constexpr int opsPerThread = 50000;

        std::atomic<int> pushCounter { 0 };
        std::atomic<int> popCounter { 0 };
        std::atomic<bool> start { false };

        std::vector<std::thread> threads;
        threads.reserve(threadCount);

        for (int t = 0; t < threadCount; ++t)
        {
            threads.emplace_back([&, t]
            {
                while (!start.load(std::memory_order_acquire))
                    std::this_thread::yield();

                const auto tid = static_cast<ThreadId>(t);

                for (int i = 0; i < opsPerThread; ++i)
                {
                    if ((i + t) % 2 == 0)
                    {
                        int value = pushCounter.fetch_add(1, std::memory_order_relaxed);
                        stack.push(value);
                    }
                    else
                    {
                        auto result = stack.pop(tid);
                        if (result.has_value())
                            popCounter.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        start.store(true, std::memory_order_release);

        for (auto& t : threads)
            t.join();

        int drained = 0;
        for (;;)
        {
            auto result = stack.pop(static_cast<ThreadId>(0));
            if (!result.has_value())
                break;
            ++drained;
        }

        const int totalPushed = pushCounter.load(std::memory_order_relaxed);
        const int totalPopped = popCounter.load(std::memory_order_relaxed) + drained;

        EXPECT_EQ(totalPushed, totalPopped);
        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackStressTest, ManyProducersManyConsumersUniqueValuesNoLossNoDuplication)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int producerCount = 8;
        constexpr int consumerCount = 8;
        constexpr int itemsPerProducer = 20000;
        constexpr int totalItems = producerCount * itemsPerProducer;

        std::atomic<int> consumedCount { 0 };
        std::atomic<bool> producersDone { false };

        std::vector<std::thread> producers;
        std::vector<std::thread> consumers;
        std::vector<std::vector<int>> consumed(consumerCount);

        producers.reserve(producerCount);
        consumers.reserve(consumerCount);

        for (int p = 0; p < producerCount; ++p)
        {
            producers.emplace_back([&, p]
            {
                for (int i = 0; i < itemsPerProducer; ++i)
                {
                    const int value = p * itemsPerProducer + i;
                    stack.push(value);
                }
            });
        }

        for (int c = 0; c < consumerCount; ++c)
        {
            consumers.emplace_back([&, c]
            {
                auto& local = consumed[c];
                local.reserve(totalItems / consumerCount + 128);

                const auto tid = static_cast<ThreadId>(c);

                for (;;)
                {
                    int current = consumedCount.load(std::memory_order_acquire);
                    if (current >= totalItems && producersDone.load(std::memory_order_acquire))
                        break;

                    auto value = stack.pop(tid);
                    if (!value.has_value())
                    {
                        if (producersDone.load(std::memory_order_acquire) &&
                            consumedCount.load(std::memory_order_acquire) >= totalItems)
                        {
                            break;
                        }

                        std::this_thread::yield();
                        continue;
                    }

                    local.push_back(*value);
                    consumedCount.fetch_add(1, std::memory_order_release);
                }
            });
        }

        for (auto& t : producers)
            t.join();

        producersDone.store(true, std::memory_order_release);

        while (consumedCount.load(std::memory_order_acquire) < totalItems)
            std::this_thread::yield();

        for (auto& t : consumers)
            t.join();

        std::vector<int> all;
        all.reserve(totalItems);

        for (auto& local : consumed)
            all.insert(all.end(), local.begin(), local.end());

        ASSERT_EQ(static_cast<int>(all.size()), totalItems);

        std::ranges::sort(all);
        for (int i = 0; i < totalItems; ++i)
            ASSERT_EQ(all[i], i);

        EXPECT_TRUE(stack.empty());
    }

    TYPED_TEST(TreiberStackStressTest, RepeatedFillAndDrainCycles)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int cycles = 100;
        constexpr int itemsPerCycle = 5000;

        for (int cycle = 0; cycle < cycles; ++cycle)
        {
            std::vector<std::thread> producers;
            producers.reserve(4);

            for (int p = 0; p < 4; ++p)
            {
                producers.emplace_back([&, p]
                {
                    for (int i = 0; i < itemsPerCycle; ++i)
                        stack.push(cycle * 1000000 + p * itemsPerCycle + i);
                });
            }

            for (auto& t : producers)
                t.join();

            int popped = 0;
            for (;;)
            {
                auto result = stack.pop(static_cast<ThreadId>(0));
                if (!result.has_value())
                    break;
                ++popped;
            }

            EXPECT_EQ(popped, 4 * itemsPerCycle);
            EXPECT_TRUE(stack.empty());
        }
    }

    TYPED_TEST(TreiberStackStressTest, SoakTestForFixedDuration)
    {
        TestAllocator blockAllocator;
        TypeParam domain = makeDomain<TypeParam>(blockAllocator);
        TestAllocator allocator;
        Stack<TypeParam, int> stack(domain, allocator);

        constexpr int threadCount = 8;
        const auto duration = std::chrono::seconds(2);

        std::atomic<bool> start { false };
        std::atomic<bool> stop { false };
        std::atomic<int> nextValue { 0 };
        std::atomic<int> successfulPops { 0 };

        std::vector<std::thread> threads;
        threads.reserve(threadCount);

        for (int t = 0; t < threadCount; ++t)
        {
            threads.emplace_back([&, t]
            {
                const auto tid = static_cast<ThreadId>(t);

                while (!start.load(std::memory_order_acquire))
                    std::this_thread::yield();

                while (!stop.load(std::memory_order_acquire))
                {
                    if ((t % 2) == 0)
                    {
                        stack.push(nextValue.fetch_add(1, std::memory_order_relaxed));
                    }
                    else
                    {
                        auto result = stack.pop(tid);
                        if (result.has_value())
                            successfulPops.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            });
        }

        start.store(true, std::memory_order_release);
        std::this_thread::sleep_for(duration);
        stop.store(true, std::memory_order_release);

        for (auto& t : threads)
            t.join();

        int drained = 0;
        for (;;)
        {
            auto result = stack.pop(static_cast<ThreadId>(0));
            if (!result.has_value())
                break;
            ++drained;
        }

        const int totalPushed = nextValue.load(std::memory_order_relaxed);
        const int totalPopped = successfulPops.load(std::memory_order_relaxed) + drained;

        EXPECT_EQ(totalPushed, totalPopped);
        EXPECT_TRUE(stack.empty());
    }
}