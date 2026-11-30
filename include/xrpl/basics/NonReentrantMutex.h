#pragma once

#include <xrpl/basics/contract.h>

#include <atomic>
#include <mutex>
#include <thread>

namespace xrpl {

/**
 * A mutex that ends the program when the thread that owns it locks it again.
 *
 * Locking a `std::mutex` a second time from the thread that already owns it
 * is undefined; in practice the thread waits for itself forever. This class
 * turns that into a logicError() at the point of the second lock, in every
 * build type, which makes it suitable for code that used to depend on a
 * `std::recursive_mutex` and must be shown not to re-enter any more.
 *
 * Unlocking from a thread that does not own the mutex is reported the same
 * way.
 *
 * The check adds a read of the calling thread's identity, a relaxed load and
 * a relaxed store to each operation.
 *
 * Meets the Lockable requirements.
 */
class NonReentrantMutex
{
public:
    NonReentrantMutex() = default;

    NonReentrantMutex(NonReentrantMutex const&) = delete;

    NonReentrantMutex&
    operator=(NonReentrantMutex const&) = delete;

    void
    lock()
    {
        if (ownedByCaller())
            logicError("xrpl::NonReentrantMutex::lock : already owned by the calling thread");

        mutex_.lock();
        owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
    }

    [[nodiscard]] bool
    try_lock()  // NOLINT(readability-identifier-naming)
    {
        if (ownedByCaller())
            logicError("xrpl::NonReentrantMutex::try_lock : already owned by the calling thread");

        if (!mutex_.try_lock())
            return false;

        owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
        return true;
    }

    void
    unlock()
    {
        if (!ownedByCaller())
            logicError("xrpl::NonReentrantMutex::unlock : not owned by the calling thread");

        owner_.store(std::thread::id{}, std::memory_order_relaxed);
        mutex_.unlock();
    }

private:
    /**
     * Whether the calling thread owns the mutex.
     *
     * Only the owner writes its own identity, under the lock, and clears it
     * before unlocking. Any other thread therefore reads either no owner or
     * somebody else's identity, never its own, so the read needs no
     * ordering.
     */
    [[nodiscard]] bool
    ownedByCaller() const noexcept
    {
        return owner_.load(std::memory_order_relaxed) == std::this_thread::get_id();
    }

    std::mutex mutex_;
    std::atomic<std::thread::id> owner_;
};

}  // namespace xrpl
