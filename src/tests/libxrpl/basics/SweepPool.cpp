#include <xrpl/basics/SweepPool.h>

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <vector>

namespace xrpl {

TEST(SweepPoolTest, no_helpers_runs_on_the_caller)
{
    SweepPool pool;
    EXPECT_EQ(pool.participants(), 1);

    auto const caller = std::this_thread::get_id();
    int calls = 0;

    pool.run([&](std::size_t participant) {
        EXPECT_EQ(participant, 0);
        EXPECT_EQ(std::this_thread::get_id(), caller);
        ++calls;
    });

    EXPECT_EQ(calls, 1);
}

TEST(SweepPoolTest, every_participant_runs_once_with_its_own_index)
{
    static constexpr std::size_t kHelpers = 3;

    SweepPool pool(kHelpers);
    ASSERT_EQ(pool.participants(), kHelpers + 1);

    auto const caller = std::this_thread::get_id();

    for (int round = 0; round < 200; ++round)
    {
        // One slot per participant, written without synchronization: each
        // index is handed to exactly one thread, and run() returning is what
        // makes the writes visible here.
        std::array<int, kHelpers + 1> calls{};
        std::array<std::thread::id, kHelpers + 1> threads{};

        pool.run([&](std::size_t participant) {
            ++calls[participant];
            threads[participant] = std::this_thread::get_id();
        });

        for (auto const count : calls)
            ASSERT_EQ(count, 1);

        // The caller is always participant zero, and no thread appears twice.
        ASSERT_EQ(threads[0], caller);
        ASSERT_EQ(std::set<std::thread::id>(threads.begin(), threads.end()).size(), kHelpers + 1);
    }
}

TEST(SweepPoolTest, participants_can_claim_work_from_a_shared_counter)
{
    static constexpr std::size_t kItems = 64;

    SweepPool pool(3);

    for (int round = 0; round < 200; ++round)
    {
        std::array<int, kItems> visits{};
        std::atomic<std::size_t> next{0};

        pool.run([&](std::size_t) {
            for (;;)
            {
                auto const i = next.fetch_add(1, std::memory_order_relaxed);
                if (i >= kItems)
                    break;
                ++visits[i];
            }
        });

        for (auto const count : visits)
            ASSERT_EQ(count, 1);
    }
}

TEST(SweepPoolTest, accepts_const_and_mutable_callables)
{
    SweepPool pool(2);

    std::atomic<int> calls{0};

    auto const constCallable = [&](std::size_t) { ++calls; };
    pool.run(constCallable);
    EXPECT_EQ(calls, 3);

    // A callable with a non-const call operator is shared by reference, not
    // copied, so its own state is what every participant updates.
    struct Counter
    {
        std::atomic<int> count{0};

        void
        operator()(std::size_t)
        {
            ++count;
        }
    };

    Counter counter;
    pool.run(counter);
    EXPECT_EQ(counter.count, 3);
}

TEST(SweepPoolTest, a_helper_exception_is_rethrown_after_everyone_finishes)
{
    SweepPool pool(3);

    std::atomic<int> finished{0};

    EXPECT_THROW(
        pool.run([&](std::size_t participant) {
            if (participant == 2)
                throw std::runtime_error("helper");
            ++finished;
        }),
        std::runtime_error);

    // The three participants that did not throw all ran to completion before
    // run() returned.
    EXPECT_EQ(finished, 3);

    // The pool is still usable.
    std::atomic<int> calls{0};
    pool.run([&](std::size_t) { ++calls; });
    EXPECT_EQ(calls, 4);
}

TEST(SweepPoolTest, the_caller_exception_takes_precedence)
{
    SweepPool pool(3);

    std::atomic<int> started{0};

    try
    {
        pool.run([&](std::size_t participant) {
            ++started;
            if (participant == 0)
                throw std::logic_error("caller");
            throw std::runtime_error("helper");
        });
        FAIL() << "run() did not throw";
    }
    catch (std::logic_error const&)
    {
    }
    catch (...)
    {
        FAIL() << "run() threw a helper's exception";
    }

    EXPECT_EQ(started, 4);

    // A helper's exception from that run is not carried into the next one.
    EXPECT_NO_THROW(pool.run([](std::size_t) {}));
}

TEST(SweepPoolTest, concurrent_callers_are_serialized)
{
    static constexpr int kCallers = 4;
    static constexpr int kRounds = 100;

    SweepPool pool(2);

    // The number of runs whose caller is currently inside the callable.
    std::atomic<int> inside{0};
    std::atomic<bool> overlapped{false};
    std::atomic<int> total{0};

    std::vector<std::thread> callers;
    callers.reserve(kCallers);
    for (int c = 0; c < kCallers; ++c)
    {
        callers.emplace_back([&] {
            for (int round = 0; round < kRounds; ++round)
            {
                // Each run owns this counter. If two runs were ever in
                // flight together, the helpers would be working on only one
                // of them and a count would come up short.
                std::atomic<int> calls{0};

                pool.run([&](std::size_t participant) {
                    if (participant == 0 && inside.fetch_add(1) != 0)
                        overlapped = true;

                    ++calls;

                    if (participant == 0)
                        inside.fetch_sub(1);
                });

                if (calls != 3)
                    overlapped = true;
                ++total;
            }
        });
    }

    for (auto& caller : callers)
        caller.join();

    EXPECT_FALSE(overlapped);
    EXPECT_EQ(total, kCallers * kRounds);
}

TEST(SweepPoolTest, destruction_without_a_run)
{
    // Helpers that were never given work still stop and join cleanly.
    for (int i = 0; i < 50; ++i)
    {
        SweepPool const pool(4);
        EXPECT_EQ(pool.participants(), 5);
    }
}

}  // namespace xrpl
