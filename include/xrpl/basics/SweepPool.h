#pragma once

#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * A fixed set of parked threads that help the calling thread run one
 * callable to completion.
 *
 * This is a fork-join helper, not a task queue. run() wakes every helper,
 * invokes the callable on the calling thread as well, and returns only once
 * every participant has returned. Because run() blocks, the callable may
 * capture the caller's stack by reference, and whatever it wrote is visible
 * to the caller afterwards without further synchronization.
 *
 * It exists for the cache sweeps: a sweep holds the cache lock while it walks
 * the partitions, so the walk is spread over a few threads to shorten the
 * time that lock is held. The helpers are created once and reused by every
 * sweep, instead of one thread per partition per cache per sweep.
 *
 * A pool with no helpers is valid and runs everything on the caller. Tests
 * use that for a deterministic, single-threaded sweep.
 *
 * @note run() is not reentrant: the callable must not call run() on the same
 *       pool. Concurrent callers are serialized.
 */
class SweepPool
{
public:
    /**
     * @param helpers The number of threads to park. The number of
     *        participants in a run() is this plus one, for the caller.
     */
    explicit SweepPool(std::size_t helpers = 0)
    {
        threads_.reserve(helpers);
        try
        {
            for (std::size_t i = 0; i < helpers; ++i)
                threads_.emplace_back([this, participant = i + 1] { work(participant); });
        }
        catch (...)
        {
            // A thread could not be started. Release the ones that were, or
            // their destructors would terminate the process.
            stop();
            throw;
        }
    }

    ~SweepPool()
    {
        stop();
    }

    SweepPool(SweepPool const&) = delete;
    SweepPool&
    operator=(SweepPool const&) = delete;

    /**
     * @return The number of threads that take part in a run(): the helpers
     *         plus the caller. Always at least one.
     */
    [[nodiscard]] std::size_t
    participants() const noexcept
    {
        return threads_.size() + 1;
    }

    /**
     * Run a callable on every participant and wait for all of them.
     *
     * The callable is invoked once per participant, each time with a
     * distinct index in [0, participants()); the caller is always index 0.
     * It is shared, not copied, so it must be safe to invoke concurrently.
     * The usual shape is a loop that claims work items from an atomic
     * counter until none are left.
     *
     * If any invocation throws, every participant is still waited for, and
     * one of the exceptions is then rethrown here. The caller's own
     * exception takes precedence over a helper's.
     *
     * @tparam F A callable taking the participant index.
     * @param f The callable. It is only referenced for the duration of the
     *        call.
     */
    template <class F>
        requires std::invocable<F&, std::size_t>
    void
    run(F&& f)
    {
        using Callable = std::remove_reference_t<F>;

        dispatch(
            [](void* context, std::size_t participant) {
                (*static_cast<Callable*>(context))(participant);
            },
            // The cast drops a possible const, which the lambda above
            // restores: Callable keeps the qualification of F.
            const_cast<void*>(static_cast<void const*>(std::addressof(f))));
    }

private:
    using Task = void (*)(void* context, std::size_t participant);

    void
    dispatch(Task task, void* context)
    {
        // One run at a time. The sweeps are sequential, so this is not
        // expected to be contended; it keeps a second caller from
        // overwriting the task the helpers are working on.
        std::scoped_lock const serialize(runMutex_);

        if (threads_.empty())
        {
            task(context, 0);
            return;
        }

        {
            std::scoped_lock const lock(mutex_);
            XRPL_ASSERT(pending_ == 0, "xrpl::SweepPool::dispatch : no run in progress");
            task_ = task;
            context_ = context;
            pending_ = threads_.size();
            ++generation_;
        }
        wake_.notify_all();

        std::exception_ptr error;
        try
        {
            task(context, 0);
        }
        catch (...)
        {
            error = std::current_exception();
        }

        // The helpers reference the caller's stack through `context`, so
        // this wait must happen on every path out of the function.
        {
            std::unique_lock lock(mutex_);
            done_.wait(lock, [this] { return pending_ == 0; });
            task_ = nullptr;
            context_ = nullptr;
            if (!error)
                error = std::move(error_);
            error_ = nullptr;
        }

        if (error)
            std::rethrow_exception(error);
    }

    void
    work(std::size_t participant)
    {
        beast::setCurrentThreadName("sweep #" + std::to_string(participant));

        std::uint64_t seen = 0;

        std::unique_lock lock(mutex_);
        for (;;)
        {
            wake_.wait(lock, [this, seen] { return stop_ || generation_ != seen; });

            if (stop_)
                return;

            seen = generation_;
            auto const task = task_;
            auto const context = context_;

            lock.unlock();

            std::exception_ptr error;
            try
            {
                task(context, participant);
            }
            catch (...)
            {
                error = std::current_exception();
            }

            lock.lock();

            if (error && !error_)
                error_ = std::move(error);

            // Notified with the mutex held: the completion state lives in
            // the pool, not on the caller's stack, so the caller cannot
            // return and invalidate anything while this thread is still
            // inside the notification.
            if (--pending_ == 0)
                done_.notify_one();
        }
    }

    void
    stop() noexcept
    {
        {
            std::scoped_lock const lock(mutex_);
            stop_ = true;
        }
        wake_.notify_all();

        for (auto& thread : threads_)
        {
            if (thread.joinable())
                thread.join();
        }
    }

    // Serializes callers of run().
    std::mutex runMutex_;

    // Protects everything below.
    std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable done_;

    // The callable of the run in progress, type-erased.
    Task task_{nullptr};
    void* context_{nullptr};

    // Incremented for each run, so a helper can tell a new run from a
    // spurious wakeup.
    std::uint64_t generation_{0};

    // Helpers that have not yet finished the run in progress.
    std::size_t pending_{0};

    // The first exception a helper threw during the run in progress.
    std::exception_ptr error_;

    bool stop_{false};

    // Declared last: the threads use every member above.
    std::vector<std::thread> threads_;
};

}  // namespace xrpl
