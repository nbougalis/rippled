#include <xrpl/core/ClosureCounter.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <utility>

namespace xrpl::tests {

namespace {

/**
 * A string that counts the copies and moves it went through, so that a test
 * can tell how an argument travelled through a wrapped closure.
 */
class TrackedString
{
public:
    int copies = {0};
    int moves = {0};
    std::string str;

    TrackedString() = delete;

    explicit TrackedString(char const* rhs) : str(rhs)
    {
    }

    TrackedString(TrackedString const& rhs) : copies(rhs.copies + 1), moves(rhs.moves), str(rhs.str)
    {
    }

    TrackedString(TrackedString&& rhs) noexcept
        : copies(rhs.copies), moves(rhs.moves + 1), str(std::move(rhs.str))
    {
    }

    TrackedString&
    operator=(TrackedString const& rhs) = delete;

    TrackedString&
    operator+=(char const* rhs)
    {
        str += rhs;
        return *this;
    }

    friend TrackedString
    operator+(TrackedString const& s, char const* rhs)
    {
        TrackedString ret{s};
        ret.str += rhs;
        return ret;
    }
};

}  // namespace

TEST(ClosureCounter, wraps_an_rvalue_closure)
{
    ClosureCounter<void> counter;
    EXPECT_EQ(counter.count(), 0u);

    int evidence = 0;
    auto wrapped = counter.wrap([&evidence] { ++evidence; });
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);
    EXPECT_EQ(evidence, 0);

    (*wrapped)();
    EXPECT_EQ(evidence, 1);
    (*wrapped)();
    EXPECT_EQ(evidence, 2);

    // Destroying the substitute releases its count.
    wrapped.reset();
    EXPECT_EQ(counter.count(), 0u);
}

TEST(ClosureCounter, wraps_a_non_const_lvalue_closure)
{
    ClosureCounter<void, int> counter;
    EXPECT_EQ(counter.count(), 0u);

    int evidence = 0;
    auto setInt = [&evidence](int i) { evidence = i; };
    auto wrapped = counter.wrap(setInt);
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);
    EXPECT_EQ(evidence, 0);

    (*wrapped)(5);
    EXPECT_EQ(evidence, 5);
    (*wrapped)(11);
    EXPECT_EQ(evidence, 11);

    wrapped.reset();
    EXPECT_EQ(counter.count(), 0u);
}

TEST(ClosureCounter, wraps_a_const_lvalue_closure)
{
    ClosureCounter<int, int, int> counter;
    EXPECT_EQ(counter.count(), 0u);

    auto const sum = [](int ii, int jj) { return ii + jj; };
    auto wrapped = counter.wrap(sum);
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    EXPECT_EQ((*wrapped)(5, 2), 7);
    EXPECT_EQ((*wrapped)(2, -8), -6);

    wrapped.reset();
    EXPECT_EQ(counter.count(), 0u);
}

TEST(ClosureCounter, passes_an_argument_by_value)
{
    ClosureCounter<TrackedString, TrackedString> counter;
    EXPECT_EQ(counter.count(), 0u);

    auto wrapped = counter.wrap([](TrackedString in) { return in += "!"; });
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    TrackedString const strValue("value");
    TrackedString const result = (*wrapped)(strValue);

    // One copy is made passing the argument to the substitute, which moves it
    // on into the closure. The closure returns what operator+= returns, a
    // reference, and that costs the second copy.
    EXPECT_EQ(result.copies, 2);
    EXPECT_EQ(result.moves, 1);
    EXPECT_EQ(result.str, "value!");
    EXPECT_EQ(strValue.str, "value");
}

TEST(ClosureCounter, passes_a_const_lvalue_reference_argument)
{
    ClosureCounter<TrackedString, TrackedString const&> counter;
    EXPECT_EQ(counter.count(), 0u);

    auto wrapped = counter.wrap([](TrackedString const& in) { return in + "!"; });
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    TrackedString const strConstLValue("const lvalue");
    TrackedString const result = (*wrapped)(strConstLValue);

    // The moves are not checked: whether operator+ moves its result out or
    // elides that move is up to the compiler.
    EXPECT_EQ(result.copies, 1);
    EXPECT_EQ(result.str, "const lvalue!");
    EXPECT_EQ(strConstLValue.str, "const lvalue");
}

TEST(ClosureCounter, passes_a_non_const_lvalue_reference_argument)
{
    ClosureCounter<TrackedString, TrackedString&> counter;
    EXPECT_EQ(counter.count(), 0u);

    auto wrapped = counter.wrap([](TrackedString& in) { return in += "!"; });
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    TrackedString strLValue("lvalue");
    TrackedString const result = (*wrapped)(strLValue);

    EXPECT_EQ(result.copies, 1);
    EXPECT_EQ(result.moves, 0);
    EXPECT_EQ(result.str, "lvalue!");
    EXPECT_EQ(strLValue.str, result.str);
}

TEST(ClosureCounter, passes_an_rvalue_reference_argument)
{
    ClosureCounter<TrackedString, TrackedString&&> counter;
    EXPECT_EQ(counter.count(), 0u);

    auto wrapped = counter.wrap([](TrackedString&& in) {
        in += "!";
        return std::move(in);
    });
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    // Long enough to (probably) defeat the small string optimization, so that
    // the moved-from string ends up empty.
    TrackedString strRValue("rvalue abcdefghijklmnopqrstuvwxyz");
    TrackedString const result = (*wrapped)(std::move(strRValue));

    EXPECT_EQ(result.copies, 0);
    EXPECT_EQ(result.moves, 1);
    EXPECT_EQ(result.str, "rvalue abcdefghijklmnopqrstuvwxyz!");
    EXPECT_TRUE(strRValue.str.empty());  // NOLINT(bugprone-use-after-move)
}

TEST(ClosureCounter, copies_take_a_count_and_moves_transfer_it)
{
    ClosureCounter<void> counter;
    EXPECT_EQ(counter.count(), 0u);
    {
        auto const wrapped1 = counter.wrap([] {});
        EXPECT_EQ(counter.count(), 1u);
        {
            // A copy takes a count of its own.
            auto wrapped2(wrapped1);
            EXPECT_EQ(counter.count(), 2u);
            {
                // A move transfers the count, and leaves the moved-from
                // substitute without one.
                auto const wrapped3(std::move(wrapped2));
                EXPECT_EQ(counter.count(), 2u);
                {
                    // Another closure takes another count.
                    auto const wrapped4 = counter.wrap([] {});
                    EXPECT_EQ(counter.count(), 3u);
                }
                EXPECT_EQ(counter.count(), 2u);
            }
            EXPECT_EQ(counter.count(), 1u);
        }
        // The moved-from substitute had no count left to release.
        EXPECT_EQ(counter.count(), 1u);
    }
    EXPECT_EQ(counter.count(), 0u);
}

TEST(ClosureCounter, join_does_not_wait_when_nothing_is_in_flight)
{
    ClosureCounter<void> counter;
    {
        auto const wrapped = counter.wrap([] {});
        EXPECT_EQ(counter.count(), 1u);
    }
    EXPECT_EQ(counter.count(), 0u);
    EXPECT_FALSE(counter.joined());
    EXPECT_FALSE(counter.drained());

    EXPECT_EQ(counter.join(), std::chrono::milliseconds::zero());
    EXPECT_TRUE(counter.joined());
    EXPECT_TRUE(counter.drained());
}

TEST(ClosureCounter, wrap_returns_nullopt_after_join)
{
    ClosureCounter<void> counter;
    EXPECT_TRUE(counter.wrap([] {}));

    counter.join();

    // A closure that is turned away must not stay counted.
    EXPECT_FALSE(counter.wrap([] {}));
    EXPECT_EQ(counter.count(), 0u);
}

TEST(ClosureCounter, join_blocks_until_the_last_closure_is_destroyed)
{
    ClosureCounter<void> counter;
    auto wrapped = counter.wrap([] {});
    ASSERT_TRUE(wrapped);
    EXPECT_EQ(counter.count(), 1u);

    // join() is expected to block, so it runs on a thread of its own.
    std::atomic<bool> joinReturned{false};
    std::chrono::milliseconds waited{};
    std::thread joiner{[&counter, &joinReturned, &waited] {
        waited = counter.join();
        joinReturned = true;
    }};

    // Wait for the thread to get as far as join().
    while (!counter.joined())
        std::this_thread::yield();

    // That the thread is still blocked a little later does not prove that
    // join() waits for the closure, but it improves confidence.
    std::this_thread::sleep_for(std::chrono::milliseconds{5});
    EXPECT_FALSE(joinReturned);
    EXPECT_FALSE(counter.drained());

    // Destroying the last substitute is what lets join() return.
    wrapped.reset();
    EXPECT_EQ(counter.count(), 0u);

    joiner.join();
    EXPECT_TRUE(joinReturned);
    EXPECT_TRUE(counter.drained());

    // join() starts its clock only after it has closed the gate, so the wait it
    // reports can be shorter than the sleep above. Any wait at all is rounded
    // up to a whole millisecond, though.
    EXPECT_GT(waited, std::chrono::milliseconds::zero());
}

}  // namespace xrpl::tests
