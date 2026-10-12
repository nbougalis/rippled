#pragma once

#include <xrpl/beast/utility/instrumentation.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace xrpl {

/**
 * Tracks in-flight closures so that shutdown can wait for their completion.
 *
 * This class lets callers register closures (completion handlers for
 * asynchronous operations) and, later, block on them until every one
 * has been destroyed.
 *
 * The lifetime of a ClosureCounter has two distinct phases:
 *
 * - The initial phase begins with a caller registering a closure by
 *   passing it to @ref wrap. This produces a substitute object that
 *   handles reference counting and can be invoked with the same set
 *   of parameters as the original.
 *
 * - The next phase begins when @ref join is called; the call blocks
 *   until the reference count drops to zero. During this phase, any
 *   calls to @ref wrap will return `std::nullopt`.
 *
 * All operations are lock-free and can be called concurrently. The
 * only exception is `join` itself, which blocks by design.
 *
 * @note Destroying the counter performs a join, which will block
 *       until all substitutes referencing the counter finish.
 *
 * @tparam Ret The return type of the closure.
 * @tparam Args The argument types of the closure.
 */
template <typename Ret, typename... Args>
class ClosureCounter
{
    // Set, and never cleared, by join(): no new closures are admitted.
    static constexpr std::uint32_t kJoinedFlag = 0x80000000;

    // Set once a join has completed: by the closure that releases the
    // last count, when it is done with this object, or by join() itself
    // if nothing was in flight.
    static constexpr std::uint32_t kDrainedFlag = 0x40000000;

    static constexpr std::uint32_t kCountMask = 0x00FFFFFF;

    // These decode a snapshot of state_.
    [[nodiscard]] static constexpr bool
    joined(std::uint32_t s) noexcept
    {
        return (s & kJoinedFlag) != 0;
    }

    [[nodiscard]] static constexpr bool
    drained(std::uint32_t s) noexcept
    {
        return (s & kDrainedFlag) != 0;
    }

    [[nodiscard]] static constexpr std::uint32_t
    count(std::uint32_t s) noexcept
    {
        return s & kCountMask;
    }

    // True if s is a state that the operations here can legitimately
    // produce: nothing is set outside the two flags and the count.
    [[nodiscard]] static constexpr bool
    valid(std::uint32_t s) noexcept
    {
        return (s & ~(kJoinedFlag | kDrainedFlag | kCountMask)) == 0;
    }

    /**
     * The state of this counter.
     *
     * The top 8 bits are flags and the low 24 bits represent the in-flight
     * closure counter. Not all flag bits are used and any unused bits must
     * be set to 0.
     *
     * @note we explicitly use a 32-bit unsigned integer type for this so
     *       that we can leverage glibc's use of futex on Linux.
     */
    std::atomic<std::uint32_t> state_{0};

    /**
     * Takes one additional count.
     *
     * This does not consult the gate (i.e. whether this is joined) and
     * returns the state as it was before.
     *
     * @return The state, as it was before the extra count was taken.
     */
    std::uint32_t
    increment() noexcept
    {
        auto const prev = state_.fetch_add(1, std::memory_order::relaxed);
        XRPL_ASSERT(valid(prev + 1), "xrpl::ClosureCounter::increment : valid state");
        return prev;
    }

    void
    decrement() noexcept
    {
        // Release: the joiner's acquire load must observe everything
        // the closure wrote before it died.
        auto const prev = state_.fetch_sub(1, std::memory_order::acq_rel);
        XRPL_ASSERT(count(prev) != 0, "xrpl::ClosureCounter::decrement : count was 0");
        XRPL_ASSERT(valid(prev - 1), "xrpl::ClosureCounter::decrement : valid state");

        // If the closure has been joined and we were the last count, it
        // is our responsibility to wake anyone waiting for the count to
        // drop to zero.
        if (joined(prev) && count(prev) == 1)
        {
            state_.notify_all();

            // This must be our last access: join() returns only once it
            // sees this flag, and the counter may be destroyed right after.
            state_.fetch_or(kDrainedFlag, std::memory_order::release);
        }
    }

    /**
     * Ownership of one unit of a ClosureCounter's in-flight count.
     *
     * Every live, non-inert substitute holds exactly one count, and this
     * base class is where that ownership lives. Its special members define
     * the complete count discipline:
     *
     * - The adopting constructor takes a count the caller has already paid
     *   for (@ref wrap increments as its gate check and hands the count to
     *   the substitute it constructs). It does not increment.
     * - The copy constructor pays for its own count.
     * - The move constructor transfers ownership; the moved-from instance
     *   becomes inert and does not decrement (and should also not permit
     *   invocation).
     * - The destructor releases the count, if one is held.
     *
     * This is a base class instead of a member to ensure that the decrement
     * only happens AFTER the closure's destructor has completed, since join
     * must not return while any part of a closure, including its destructor
     * which may release captured resources, is still executing.
     *
     * A null counter pointer denotes an inert holder: one that was moved
     * from, or a copy of one. Inert holders take no part in counting.
     */
    class CountHolder
    {
    protected:
        ClosureCounter* counter_;

        explicit CountHolder(ClosureCounter* c) noexcept : counter_(c)
        {
        }

        CountHolder(CountHolder const& o) noexcept : counter_(o.counter_)
        {
            if (counter_)
                counter_->increment();
        }

        CountHolder(CountHolder&& o) noexcept : counter_(std::exchange(o.counter_, nullptr))
        {
        }

        CountHolder&
        operator=(CountHolder&& other) = delete;

        CountHolder&
        operator=(CountHolder const& other) = delete;

        ~CountHolder()
        {
            if (counter_)
                counter_->decrement();
        }
    };

    template <typename Closure>
        requires std::is_invocable_r_v<Ret, std::remove_reference_t<Closure>&, Args...>
    class Substitute : CountHolder
    {
        std::remove_reference_t<Closure> closure_;

    public:
        Substitute(
            ClosureCounter& counter,
            Closure&& closure)  // NOLINT(cppcoreguidelines-rvalue-reference-param-not-moved)
            noexcept(std::is_nothrow_constructible_v<decltype(closure_), Closure&&>)
            : CountHolder(&counter), closure_(std::forward<Closure>(closure))
        {
        }

        Substitute(Substitute const&) = default;
        Substitute&
        operator=(Substitute const&) = delete;

        Substitute(Substitute&&) = default;
        Substitute&
        operator=(Substitute&&) = delete;

        // Note that Args is not deduced, it is explicit.  So Args&&
        // would be an rvalue reference, not a forwarding reference.  We
        // want to forward exactly what the user declared.
        Ret
        operator()(Args... args) noexcept(
            std::is_nothrow_invocable_r_v<Ret, decltype(closure_)&, Args...>)
        {
            XRPL_ASSERT(
                this->counter_ != nullptr,
                "xrpl::ClosureCounter::Substitute::operator() : not inert");
            return closure_(std::forward<Args>(args)...);
        }
    };

public:
    ClosureCounter() = default;

    ClosureCounter(ClosureCounter const&) = delete;
    ClosureCounter&
    operator=(ClosureCounter const&) = delete;

    /**
     * Destructor verifies all in-flight closures are complete.
     */
    ~ClosureCounter() noexcept
    {
        join();
    }

    /**
     * Returns once all counted in-flight closures are destroyed.
     *
     * @return The time spent waiting for the closures to be destroyed.
     */
    std::chrono::milliseconds
    join() noexcept
    {
        auto s = state_.fetch_or(kJoinedFlag, std::memory_order::acq_rel);

        XRPL_ASSERT(valid(s), "xrpl::ClosureCounter::join : valid state");

        if (count(s) == 0)
        {
            // If nothing was in flight, nothing can set the drained flag for
            // us, so we do it ourselves.
            state_.fetch_or(kDrainedFlag, std::memory_order::release);
            return {};
        }

        auto const start = std::chrono::steady_clock::now();

        // fetch_or returns the value the atomic previously held, which may
        // not have had the flag set. We normalize the result to match that
        // or the first wait() would compare against a value the atomic no
        // longer holds and return immediately.
        s |= kJoinedFlag;

        do
        {
            state_.wait(s, std::memory_order::acquire);

            s = state_.load(std::memory_order::acquire);
        } while (count(s) != 0);

        // The closure that released the last count wakes us first and sets
        // the drained flag last. We must not return before it has, because
        // we may destroy this object prematurely.
        while (!drained(state_.load(std::memory_order::acquire)))
            std::this_thread::yield();

        return std::chrono::ceil<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
    }

    /**
     * Wrap the passed closure with a reference counter.
     *
     * @param closure Closure that accepts Args parameters and returns Ret.
     * @return If join() has been called returns std::nullopt.  Otherwise
     *         returns a std::optional that wraps closure with a
     *         reference counter.
     */
    template <typename Closure>
        requires std::is_invocable_r_v<Ret, std::remove_reference_t<Closure>&, Args...>
    std::optional<Substitute<Closure>>
    wrap(Closure&& closure)
    {
        // Take a count only while the gate is open. A count is never taken
        // and then given back, so once joined is set the only 1 -> 0
        // transition is the one made by the last real closure.
        auto s = state_.load(std::memory_order::relaxed);

        do
        {
            if (joined(s))
                return std::nullopt;
        } while (!state_.compare_exchange_weak(s, s + 1, std::memory_order::relaxed));

        XRPL_ASSERT(valid(s + 1), "xrpl::ClosureCounter::wrap : valid state");

        return std::make_optional<Substitute<Closure>>(*this, std::forward<Closure>(closure));
    }

    /**
     * Current number of Closures outstanding.  Only useful for testing.
     */
    [[nodiscard]] std::uint32_t
    count() const noexcept
    {
        return count(state_.load(std::memory_order::relaxed));
    }

    /**
     * Returns true if this has been joined.
     *
     * Even if true is returned, counted closures may still be in flight.
     * However if (joined() && (count() == 0)) there should be no more
     * counted closures in flight.
     */
    [[nodiscard]] bool
    joined() const noexcept
    {
        return joined(state_.load(std::memory_order::relaxed));
    }

    /**
     * Returns true once a join has completed.
     *
     * At that point no counted closure is in flight, and none of them is
     * still using this object.
     */
    [[nodiscard]] bool
    drained() const noexcept
    {
        return drained(state_.load(std::memory_order::acquire));
    }
};

}  // namespace xrpl
