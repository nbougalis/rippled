#pragma once

#include <xrpl/basics/safe_cast.h>

#include <boost/core/type_name.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace xrpl {

/**
 * Whether to track object counts at all. Disabling it removes the overhead almost entirely.
 */
static constexpr bool kTrackObjectCounts = true;

/**
 * Manages all counted object types.
 *
 * Counters register themselves on a lock-free intrusive list maintained
 * by this object when constructed. Because counters are never removed,
 * the ABA problem does not apply.
 *
 * The registry is iterable as a forward range.
 */
class CountedObjects
{
public:
    /**
     * Implementation for @ref CountedObject.
     *
     * A counter keeps two running totals, of constructions and of
     * destructions, and derives the number of outstanding objects from them.
     *
     * @internal
     */
    class Counter
    {
    public:
        /**
         * Creates the counter and adds it to the registry.
         *
         * @param name The name under which the counter is reported.
         */
        Counter(std::string name) noexcept;

        // Counters are intrusive list nodes whose addresses are published
        // in the registry; they must never be copied or moved. The atomic
        // members already force this, but we make it explicit.
        Counter(Counter const&) = delete;
        Counter&
        operator=(Counter const&) = delete;
        Counter(Counter&&) = delete;
        Counter&
        operator=(Counter&&) = delete;

        /**
         * Adds a batch of constructions and destructions to the totals.
         *
         * @ref CountedObject calls this when a thread flushes its local
         * counts.
         */
        void
        aggregate(std::uint32_t constructionCount, std::uint32_t destructionCount) noexcept
        {
            constructionCount_.fetch_add(constructionCount, std::memory_order::relaxed);
            destructionCount_.fetch_add(destructionCount, std::memory_order::relaxed);
        }

        /**
         * The number of outstanding objects.
         *
         * Threads flush their counts in batches (see @ref CountedObject),
         * so this can differ from the real number by up to 255 for every
         * live thread which has touched the type.
         *
         * The result is clamped to the range of the return type.
         */
        [[nodiscard]] std::uint32_t
        count() const noexcept
        {
            // Destructions are loaded first, so that activity between the
            // two loads can only raise the result. A thread can still flush
            // destructions before another thread has flushed the matching
            // constructions, which is why the result is clamped at zero.
            auto const destructionCount = destructionCount_.load(std::memory_order::relaxed);
            auto const constructionCount = constructionCount_.load(std::memory_order::relaxed);

            return checkedCast<std::uint32_t>(std::clamp<std::uint64_t>(
                constructionCount - std::min(constructionCount, destructionCount),
                std::numeric_limits<std::uint32_t>::min(),
                std::numeric_limits<std::uint32_t>::max()));
        }

        /** The name under which the counter is reported. */
        [[nodiscard]] std::string const&
        name() const noexcept
        {
            return name_;
        }

    private:
        friend class CountedObjects;

        // These only ever grow. They are 64 bits wide so that they cannot wrap
        // in practice: at 1 GHz it would take about 584 years.
        std::atomic<std::uint64_t> constructionCount_ = 0;
        std::atomic<std::uint64_t> destructionCount_ = 0;

        // The next counter in the registry. Written once, before the
        // counter is published.
        Counter* next_ = nullptr;
        std::string const name_;
    };

    /**
     * Iterates over the registered counters, most recently registered first.
     */
    class Iterator
    {
    public:
        // NOLINTBEGIN(readability-identifier-naming)
        using value_type = Counter const;
        using reference = value_type&;
        using pointer = value_type*;
        using difference_type = std::ptrdiff_t;
        using iterator_category = std::forward_iterator_tag;
        // NOLINTEND(readability-identifier-naming)

        explicit Iterator(Counter* c = nullptr) noexcept : current_(c)
        {
        }

        reference
        operator*() const noexcept
        {
            return *current_;
        }

        pointer
        operator->() const noexcept
        {
            return current_;
        }

        Iterator&
        operator++() noexcept
        {
            current_ = current_->next_;
            return *this;
        }

        Iterator
        operator++(int) noexcept
        {
            auto tmp = *this;
            ++*this;
            return tmp;
        }

        bool
        operator==(Iterator const&) const noexcept = default;

    private:
        Counter* current_;
    };

    constexpr CountedObjects() noexcept = default;

    [[nodiscard]] auto
    begin() const noexcept
    {
        return Iterator{head_.load(std::memory_order::acquire)};
    }

    [[nodiscard]] auto
    end() const noexcept
    {
        return Iterator{};
    }

    /**
     * Whether any counter has been registered.
     *
     * This is `false` when counts are not being tracked, and also until
     * the first counter has been constructed.
     */
    [[nodiscard]] bool
    enabled() const noexcept
    {
        return head_.load(std::memory_order::relaxed) != nullptr;
    }

private:
    // The most recently registered counter.
    std::atomic<Counter*> head_ = nullptr;
};

/**
 * The global counted object registry.
 */
inline constinit CountedObjects gCountedObjects;

inline CountedObjects::Counter::Counter(std::string name) noexcept
    : next_(gCountedObjects.head_.load(std::memory_order::relaxed)), name_(std::move(name))
{
    // Only link the object if we are tracking counts
    if (kTrackObjectCounts)
    {
        while (!gCountedObjects.head_.compare_exchange_weak(
            next_, this, std::memory_order::release, std::memory_order::relaxed))
            ;
    }
}

namespace detail {

/**
 * The part of @ref CountedObject which does not depend on the type which
 * is being counted.
 *
 * Everything in here is static: the class only exists to give the
 * per-type template a common place to take its helpers from.
 */
class CountedObjectBase
{
protected:
    // The calling thread's counts for one type which have not been
    // flushed to the counter yet.
    struct LocalCounts
    {
        /**
         * The number of constructions on this thread since the last flush.
         */
        std::uint16_t constructionCount = 0;

        /**
         * The number of destructions on this thread since the last flush.
         */
        std::uint16_t destructionCount = 0;

        /**
         * The number of operations since the last flush.
         *
         * A flush happens whenever this wraps to zero or when the thread
         * exits. This is why it starts at the largest possible value: it
         * means that the first operation on a thread will call flush and
         * install the exit hook for that thread.
         */
        std::uint8_t operations = std::numeric_limits<std::uint8_t>::max();

        /**
         * True only after the thread has begun to exit.
         */
        bool exiting = false;
    };

    // This must stay trivially destructible. A thread_local which has a
    // non-trivial destructor has to force every access through its safe
    // initialization function, which costs several times more than the
    // counting itself.
    static_assert(std::is_trivially_destructible_v<LocalCounts>);

    // When a thread ends its thread-local counts disappear, so whatever
    // has not been flushed by then would be lost for good. One of these
    // is created for every type the first time a thread flushes it. The
    // destructor runs automatically when the thread ends.
    class ExitHook
    {
    public:
        ExitHook(CountedObjects::Counter& counter, LocalCounts& local) noexcept
            : counter_(counter), local_(local)
        {
        }

        ExitHook(ExitHook const&) = delete;
        ExitHook&
        operator=(ExitHook const&) = delete;

        ~ExitHook()
        {
            local_.exiting = true;
            flush(counter_, local_);
        }

    private:
        CountedObjects::Counter& counter_;
        LocalCounts& local_;
    };

    /**
     * Counts one construction or destruction.
     *
     * @param counter The local count to increment.
     * @param operations The number of operations since the last flush.
     * @return `true` if it is time to flush the local counts.
     */
    [[nodiscard]] static bool
    incrementCounter(std::uint16_t& counter, std::uint8_t& operations) noexcept
    {
        ++counter;
        return ++operations == 0;
    }

    /**
     * Flushes the local counts into the counter.
     */
    static void
    flush(CountedObjects::Counter& counter, LocalCounts& local) noexcept
    {
        counter.aggregate(
            std::exchange(local.constructionCount, 0), std::exchange(local.destructionCount, 0));

        // The exit hook runs once, but it is not necessarily the last thing to
        // run on the thread: thread-local objects created before the hook will
        // be destroyed after it, and their destructors could create or destroy
        // counted objects. But nothing would flush a partial batch, so we make
        // every operation flush on its own.
        if (local.exiting) [[unlikely]]
            local.operations = std::numeric_limits<std::uint8_t>::max();
    }
};

}  // namespace detail

/**
 * Tracks the number of instances of an object.
 *
 * Derived classes have their instances counted automatically. This is used
 * for reporting purposes.
 *
 * To keep construction and destruction cheap, each thread counts into a
 * thread-local pair of plain integers. Every 256 operations (and when a
 * thread exits), the thread-local counts will get flushed to the type's
 * shared counter. As a result, the total which the counter reports will
 * lag behind by up to 255 operations per live thread.
 *
 * The constructors are private and `Object` is declared as a friend so
 * that the CRTP parameter must be the deriving class itself; this will
 * catch a mistake like `class B : public CountedObject<A>` at compile
 * time instead of silently polluting A's count.
 *
 * @tparam Object The deriving class.
 *
 * @note We have no move operations by design: the move constructor and
 *       assignment operator of a derived class, if provided, will fall
 *       back to the copy counterparts for the CountedObject portion of
 *       the object, which does the right thing.
 *
 * @warning Counted objects constructed during dynamic initialization of
 *          other translation units may have their counts discarded when
 *          the counter itself is dynamically initialized. Do not create
 *          counted objects before main() begins or after it returns.
 *
 * @ingroup basics
 */
template <class Object>
    requires std::is_class_v<Object>
class CountedObject : detail::CountedObjectBase
{
    // Note: a static data member of a class template only materializes when
    // something uses it. So, when compiling with kTrackObjectCounts = false
    // these variables will not exist at all: no counter will get registered
    // and no thread-local storage will be set aside.

    // The shared counter for this type.
    static inline CountedObjects::Counter counter_{boost::core::type_name<Object>()};

    // The calling thread's counts for this type. This cannot live in the
    // base class, where there would be one for all types.
    static inline constinit thread_local LocalCounts local_{};

    // Out of line, to keep constructors and destructors small.
    [[gnu::noinline]] static void
    sync() noexcept
    {
        // Flushes what is left in `local_` when the calling thread ends.
        // Note that this must stay a local: as a static member it trips
        // GCC bug 66944 and, separately, would require that the name is
        // used for the compiler to actually create it.
        thread_local ExitHook hook{counter_, local_};

        flush(counter_, local_);
    }

    CountedObject() noexcept
    {
        if constexpr (kTrackObjectCounts)
        {
            if (incrementCounter(local_.constructionCount, local_.operations)) [[unlikely]]
                sync();
        }
    }

    // A copy is a new object, so it is counted like any other.
    CountedObject(CountedObject const&) noexcept : CountedObject()
    {
    }

    // Assignment creates no object, so there is nothing to do.
    CountedObject&
    operator=(CountedObject const&) noexcept = default;

public:
    ~CountedObject() noexcept
    {
        if constexpr (kTrackObjectCounts)
        {
            if (incrementCounter(local_.destructionCount, local_.operations)) [[unlikely]]
                sync();
        }
    }

    // The constructors are private, so this makes `Object` the only class
    // which can derive from `CountedObject<Object>`.
    friend Object;
};

}  // namespace xrpl
