#include <xrpl/basics/NonReentrantMutex.h>

#include <gtest/gtest.h>

#include <mutex>
#include <thread>
#include <vector>

namespace xrpl {

TEST(NonReentrantMutexTest, lock_and_unlock)
{
    NonReentrantMutex mutex;

    mutex.lock();
    mutex.unlock();

    // Unlocking leaves no trace of the previous owner.
    mutex.lock();
    mutex.unlock();
}

TEST(NonReentrantMutexTest, try_lock_reports_whether_it_took_the_lock)
{
    NonReentrantMutex mutex;

    ASSERT_TRUE(mutex.try_lock());

    // Another thread is refused, and is not mistaken for the owner.
    bool acquired = true;
    std::thread([&] { acquired = mutex.try_lock(); }).join();
    EXPECT_FALSE(acquired);

    mutex.unlock();

    std::thread([&] {
        acquired = mutex.try_lock();
        if (acquired)
            mutex.unlock();
    }).join();
    EXPECT_TRUE(acquired);
}

TEST(NonReentrantMutexTest, works_with_the_standard_lock_types)
{
    NonReentrantMutex first;
    NonReentrantMutex second;

    {
        std::scoped_lock const lock(first);
    }
    {
        std::unique_lock lock(first);
        lock.unlock();
        lock.lock();
    }
    {
        // Two mutexes at once goes through try_lock().
        std::scoped_lock const lock(first, second);
    }
}

TEST(NonReentrantMutexTest, excludes_other_threads)
{
    static constexpr int kThreads = 4;
    static constexpr int kIterations = 20'000;

    NonReentrantMutex mutex;
    int counter = 0;

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&] {
            for (int i = 0; i < kIterations; ++i)
            {
                std::scoped_lock const lock(mutex);
                ++counter;
            }
        });
    }
    for (auto& thread : threads)
        thread.join();

    EXPECT_EQ(counter, kThreads * kIterations);
}

TEST(NonReentrantMutexDeathTest, locking_again_from_the_owner)
{
    EXPECT_DEATH(
        {
            NonReentrantMutex mutex;
            mutex.lock();
            mutex.lock();
        },
        "already owned by the calling thread");
}

TEST(NonReentrantMutexDeathTest, trying_to_lock_again_from_the_owner)
{
    EXPECT_DEATH(
        {
            NonReentrantMutex mutex;
            mutex.lock();
            (void)mutex.try_lock();
        },
        "already owned by the calling thread");
}

TEST(NonReentrantMutexDeathTest, unlocking_without_owning)
{
    EXPECT_DEATH(
        {
            NonReentrantMutex mutex;
            mutex.unlock();
        },
        "not owned by the calling thread");
}

}  // namespace xrpl
