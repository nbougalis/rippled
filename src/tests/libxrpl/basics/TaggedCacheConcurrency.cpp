#include <xrpl/basics/IntrusivePointer.h>
#include <xrpl/basics/IntrusiveRefCounts.h>
#include <xrpl/basics/SweepPool.h>
#include <xrpl/basics/TaggedCache.h>
#include <xrpl/basics/detail/TaggedCache.ipp>  // IWYU pragma: keep
#include <xrpl/beast/clock/abstract_clock.h>
#include <xrpl/beast/utility/Journal.h>

#include <gtest/gtest.h>
#include <helpers/TestSink.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace xrpl {

namespace {

/**
 * A clock that some threads read while another moves it forward.
 */
class SharedClock : public beast::AbstractClock<std::chrono::steady_clock>
{
public:
    [[nodiscard]] time_point
    now() const override
    {
        return time_point{duration{ticks_.load(std::memory_order_relaxed)}};
    }

    void
    advance(std::chrono::seconds amount)
    {
        ticks_.fetch_add(
            std::chrono::duration_cast<duration>(amount).count(), std::memory_order_relaxed);
    }

private:
    std::atomic<rep> ticks_{0};
};

/**
 * The code that the destructor of a Probe or an IntrusiveProbe runs.
 *
 * The tests point it at the cache the object lived in. If the cache
 * destroyed an object while it held one of its locks, the call would be a
 * re-entry and end the test program.
 */
std::function<void()> gOnDestroy;

struct Probe
{
    int value{0};

    Probe() = default;

    explicit Probe(int value) : value(value)
    {
    }

    Probe(Probe const&) = delete;

    Probe&
    operator=(Probe const&) = delete;

    ~Probe()
    {
        if (gOnDestroy)
            gOnDestroy();
    }
};

struct IntrusiveProbe : IntrusiveRefCounts
{
    int value{0};

    IntrusiveProbe() = default;

    explicit IntrusiveProbe(int value) : value(value)
    {
    }

    ~IntrusiveProbe() noexcept override
    {
        if (gOnDestroy)
            gOnDestroy();
    }

    // Runs when the last strong pointer goes, which is the moment an object
    // behind a std::shared_ptr would be destroyed.
    virtual void
    partialDestructor()
    {
        if (gOnDestroy)
            gOnDestroy();
    }
};

struct TaggedCacheConcurrencyTest : public ::testing::Test
{
    // An integer is its own partition selector, so key `k` belongs to
    // partition `k % kPartitions`.
    using Key = std::uint32_t;

    using Cache = TaggedCache<Key, std::string>;
    using ProbeCache = TaggedCache<Key, Probe>;
    using IntrusiveCache = TaggedCache<
        Key,
        IntrusiveProbe,
        intr_ptr::SharedWeakUnionPtr<IntrusiveProbe>,
        intr_ptr::SharedPtr<IntrusiveProbe>>;

    static constexpr Key kPartitions = Cache::kPartitions;
    static constexpr std::chrono::seconds kExpiration{1};

    // A target size of zero means only age expires an entry.
    static constexpr int kNoTargetSize = 0;

    beast::Journal const journal{TestSink::instance()};
    SharedClock clock;

    // The number of objects destroyed while `gOnDestroy` was set.
    std::atomic<int> destroyed{0};

    /**
     * Make every destructor of a probe use `cache`, in every partition.
     */
    template <class C>
    void
    reenterOnDestroy(C& cache)
    {
        gOnDestroy = [this, &cache] {
            destroyed.fetch_add(1, std::memory_order_relaxed);
            (void)cache.size();
        };
    }

    void
    TearDown() override
    {
        gOnDestroy = nullptr;
    }
};

using TaggedCacheDeathTest = TaggedCacheConcurrencyTest;

}  // namespace

TEST_F(TaggedCacheConcurrencyTest, counts_and_keys_add_up_across_partitions)
{
    static constexpr Key kKeys = 10 * kPartitions;

    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    for (Key k = 0; k < kKeys; ++k)
        EXPECT_FALSE(cache.insert(k, std::to_string(k)));

    EXPECT_EQ(cache.size(), kKeys);
    EXPECT_EQ(cache.getTrackSize(), static_cast<int>(kKeys));
    EXPECT_EQ(cache.getCacheSize(), static_cast<int>(kKeys));

    auto keys = cache.getKeys();
    std::ranges::sort(keys);
    std::vector<Key> expected(kKeys);
    std::iota(expected.begin(), expected.end(), Key{0});
    EXPECT_EQ(keys, expected);

    // Three hits for every miss, spread over every partition.
    for (Key k = 0; k < kKeys; ++k)
    {
        for (int i = 0; i < 3; ++i)
        {
            auto const value = cache.fetch(k);
            ASSERT_NE(value, nullptr);
            EXPECT_EQ(*value, std::to_string(k));
        }
        EXPECT_EQ(cache.fetch(kKeys + k), nullptr);
    }

    EXPECT_DOUBLE_EQ(cache.rate(), 0.75);
    EXPECT_FLOAT_EQ(cache.getHitRate(), 75.0f);

    cache.reset();
    EXPECT_EQ(cache.size(), 0);
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_DOUBLE_EQ(cache.rate(), 0.0);
}

TEST_F(TaggedCacheConcurrencyTest, a_held_partition_does_not_block_the_others)
{
    using namespace std::chrono_literals;

    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    std::promise<void> inside;
    std::promise<void> release;

    // Sits in a callback, and so holds the lock of partition 0.
    std::thread holder([&] {
        cache.fetchAndModify(0, [&](std::string&) {
            inside.set_value();
            release.get_future().wait();
        });
    });
    inside.get_future().wait();

    // A key of every other partition can be used meanwhile.
    auto others = std::async(std::launch::async, [&] {
        for (Key k = 1; k < kPartitions; ++k)
        {
            cache.insert(k, std::to_string(k));
            (void)cache.fetch(k);
            cache.del(k, false);
        }
    });
    bool const othersFinished = others.wait_for(30s) == std::future_status::ready;

    // Another key of partition 0 has to wait.
    auto same = std::async(std::launch::async, [&] { return cache.fetch(kPartitions); });
    bool const sameWaited = same.wait_for(100ms) == std::future_status::timeout;

    release.set_value();
    holder.join();

    EXPECT_TRUE(othersFinished);
    EXPECT_TRUE(sameWaited);
    EXPECT_EQ(same.get(), nullptr);
}

TEST_F(TaggedCacheConcurrencyTest, fetch_and_modify_callback_is_exclusive_per_key)
{
    static constexpr int kThreads = 4;
    static constexpr int kIterations = 10'000;
    static constexpr Key kKeys = 3;

    struct Counter
    {
        int count{0};
    };

    TaggedCache<Key, Counter> cache{"test", kNoTargetSize, kExpiration, clock, journal};

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back([&] {
            for (int i = 0; i < kIterations; ++i)
            {
                // The increment is not atomic. It is exact only if no two
                // callbacks for a key ever run at once.
                cache.fetchAndModify(i % kKeys, [](Counter& counter) { ++counter.count; });
            }
        });
    }
    for (auto& thread : threads)
        thread.join();

    int total = 0;
    for (Key k = 0; k < kKeys; ++k)
    {
        auto const counter = cache.fetch(k);
        ASSERT_NE(counter, nullptr);
        total += counter->count;
    }
    EXPECT_EQ(total, kThreads * kIterations);
}

TEST_F(TaggedCacheConcurrencyTest, a_callback_may_use_another_cache)
{
    Cache outer{"outer", kNoTargetSize, kExpiration, clock, journal};
    Cache inner{"inner", kNoTargetSize, kExpiration, clock, journal};

    outer.fetchAndModify(1, [&](std::string& value) {
        inner.fetchAndModify(1, [&](std::string& nested) { nested = "inner"; });
        value = "outer";
    });

    EXPECT_EQ(*outer.fetch(1), "outer");
    EXPECT_EQ(*inner.fetch(1), "inner");
}

// Every way an object can leave a cache, with a destructor that walks the
// whole cache. The program would end if one ran while a lock was held.
TEST_F(TaggedCacheConcurrencyTest, objects_are_destroyed_outside_the_locks)
{
    ProbeCache cache{"test", kNoTargetSize, kExpiration, clock, journal};
    reenterOnDestroy(cache);

    auto const add = [&](Key key) {
        cache.canonicalizeReplaceCache(key, std::make_shared<Probe>(static_cast<int>(key)));
    };

    // del(), of an entry that only the cache holds.
    add(1);
    EXPECT_TRUE(cache.del(1, true));
    EXPECT_EQ(destroyed.load(), 1);
    add(1);
    EXPECT_TRUE(cache.del(1, false));
    EXPECT_EQ(destroyed.load(), 2);
    EXPECT_EQ(cache.size(), 0);

    // The cached object is replaced.
    add(2);
    add(2);
    EXPECT_EQ(destroyed.load(), 3);

    // The cached object is kept, and the one the caller offered is dropped.
    {
        auto offered = std::make_shared<Probe>(-2);
        EXPECT_TRUE(cache.canonicalizeReplaceClient(2, offered));
        EXPECT_EQ(offered->value, 2);
    }
    EXPECT_EQ(destroyed.load(), 4);

    // The placeholder that fetchAndModify() makes for a key that turns out
    // to be present.
    cache.fetchAndModify(2, [](Probe& probe) { probe.value = 22; });
    EXPECT_EQ(destroyed.load(), 5);

    // An entry that has aged, by a sweep on the calling thread.
    clock.advance(kExpiration);
    cache.sweep();
    EXPECT_EQ(destroyed.load(), 6);
    EXPECT_EQ(cache.size(), 0);

    // clear() and reset().
    add(3);
    add(4);
    cache.clear();
    EXPECT_EQ(destroyed.load(), 8);
    add(5);
    cache.reset();
    EXPECT_EQ(destroyed.load(), 9);
    EXPECT_EQ(cache.size(), 0);
}

TEST_F(TaggedCacheConcurrencyTest, a_pooled_sweep_destroys_objects_outside_the_locks)
{
    static constexpr Key kKeys = 2 * ProbeCache::kSweepParallelThreshold;

    ProbeCache cache{"test", kNoTargetSize, kExpiration, clock, journal};
    SweepPool pool{3};

    for (Key k = 0; k < kKeys; ++k)
        cache.canonicalizeReplaceCache(k, std::make_shared<Probe>(static_cast<int>(k)));

    // Each object is destroyed by the thread that swept its partition, and
    // walks the cache while the other threads are still sweeping.
    reenterOnDestroy(cache);
    clock.advance(kExpiration);
    cache.sweep(pool);

    EXPECT_EQ(destroyed, static_cast<int>(kKeys));
    EXPECT_EQ(cache.size(), 0);
    EXPECT_EQ(cache.getCacheSize(), 0);
}

// An object behind an intrusive pointer is destroyed in two steps, the
// second when the last weak pointer goes. The cache may hold that pointer.
TEST_F(TaggedCacheConcurrencyTest, intrusive_objects_are_destroyed_outside_the_locks)
{
    IntrusiveCache cache{"test", kNoTargetSize, kExpiration, clock, journal};
    reenterOnDestroy(cache);

    // Leaves `key` in the cache as an expired weak entry: the object has
    // been partially destroyed, and only the cache keeps its memory.
    auto const addExpired = [&](Key key) {
        auto held = intr_ptr::makeShared<IntrusiveProbe>(static_cast<int>(key));
        cache.canonicalizeReplaceCache(key, held);
        clock.advance(kExpiration);
        cache.sweep();
        ASSERT_EQ(cache.getCacheSize(), 0);
        ASSERT_EQ(cache.size(), 1);

        auto const before = destroyed.load();
        held.reset();
        ASSERT_EQ(destroyed.load(), before + 1);
    };

    // Found by fetch().
    addExpired(1);
    EXPECT_EQ(cache.fetch(1), nullptr);
    EXPECT_EQ(destroyed.load(), 2);
    EXPECT_EQ(cache.size(), 0);

    // Removed by del().
    addExpired(2);
    EXPECT_FALSE(cache.del(2, true));
    EXPECT_EQ(destroyed.load(), 4);
    EXPECT_EQ(cache.size(), 0);

    // Overwritten by canonicalize().
    addExpired(3);
    auto replacement = intr_ptr::makeShared<IntrusiveProbe>(33);
    EXPECT_FALSE(cache.canonicalizeReplaceClient(3, replacement));
    EXPECT_EQ(destroyed.load(), 6);
    EXPECT_EQ(cache.getCacheSize(), 1);

    // Swept, while the cache holds the only pointer of either kind. The
    // object is destroyed in a single step.
    replacement.reset();
    clock.advance(kExpiration);
    cache.sweep();
    EXPECT_EQ(destroyed.load(), 7);
    EXPECT_EQ(cache.size(), 0);

    // Removed by clear(), as a weak entry.
    addExpired(4);
    cache.clear();
    EXPECT_EQ(destroyed.load(), 9);
}

namespace {

/**
 * Hammer a cache from several threads, with sweeps and whole-cache queries
 * running alongside, and check that its counts come out right.
 *
 * @param make Makes the pointer the cache stores from a key.
 * @param valueOf Reads the key back from a stored object.
 */
template <class C, class Make, class ValueOf>
void
runMixedOperations(SharedClock& clock, C& cache, Make const& make, ValueOf const& valueOf)
{
    using Key = typename C::KeyType;

    static constexpr int kWorkers = 4;
    static constexpr int kIterations = 40'000;
    static constexpr Key kKeys = 1'024;

    SweepPool pool{2};
    std::atomic<bool> stop{false};
    std::atomic<int> mismatches{0};

    std::vector<std::thread> workers;
    workers.reserve(kWorkers);
    for (int w = 0; w < kWorkers; ++w)
    {
        workers.emplace_back([&, w] {
            std::mt19937 engine(w + 1);
            std::uniform_int_distribution<Key> anyKey(0, kKeys - 1);

            // Pointers held for a while, so that sweeps find entries that
            // must turn weak and fetches find weak entries to revive.
            std::vector<typename C::SharedPointerType> held(64);

            for (int i = 0; i < kIterations; ++i)
            {
                auto const key = anyKey(engine);

                switch (engine() % 8)
                {
                    case 0:
                    case 1: {
                        auto value = make(key);
                        cache.canonicalizeReplaceClient(key, value);
                        if (valueOf(*value) != key)
                            ++mismatches;
                        held[i % held.size()] = std::move(value);
                        break;
                    }
                    case 2:
                        cache.canonicalizeReplaceCache(key, make(key));
                        break;
                    case 3: {
                        auto value = make(key);
                        cache.canonicalize(key, value, [&](auto const& cached) {
                            // Always the object the cache has, never null.
                            if (!cached || valueOf(*cached) != key)
                                ++mismatches;
                            return (i & 1) == 0;
                        });
                        break;
                    }
                    case 4:
                        cache.del(key, (i & 1) == 0);
                        break;
                    default: {
                        auto value = cache.fetch(key);
                        if (value && valueOf(*value) != key)
                            ++mismatches;
                        held[i % held.size()] = std::move(value);
                        break;
                    }
                }
            }
        });
    }

    std::thread sweeper([&] {
        while (!stop.load(std::memory_order_relaxed))
        {
            clock.advance(std::chrono::seconds(1));
            cache.sweep(pool);
            std::this_thread::yield();
        }
    });

    std::thread reader([&] {
        while (!stop.load(std::memory_order_relaxed))
        {
            auto const keys = cache.getKeys();
            if (std::ranges::any_of(keys, [](Key key) { return key >= kKeys; }))
                ++mismatches;
            (void)cache.size();
            (void)cache.getCacheSize();
            (void)cache.getHitRate();
            std::this_thread::yield();
        }
    });

    for (auto& worker : workers)
        worker.join();
    stop = true;
    sweeper.join();
    reader.join();

    EXPECT_EQ(mismatches.load(), 0);

    // Every strongly held entry is tracked.
    EXPECT_GE(cache.getCacheSize(), 0);
    EXPECT_LE(cache.getCacheSize(), cache.getTrackSize());
    EXPECT_LE(cache.size(), kKeys);

    // Nothing outside the cache holds an object any more, so one sweep past
    // the expiry empties it. A count that had drifted would not reach zero.
    clock.advance(std::chrono::seconds(2));
    cache.sweep(pool);
    EXPECT_EQ(cache.getCacheSize(), 0);
    EXPECT_EQ(cache.getTrackSize(), 0);
}

}  // namespace

TEST_F(TaggedCacheConcurrencyTest, mixed_operations_leave_the_counts_consistent)
{
    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    runMixedOperations(
        clock,
        cache,
        [](Key key) { return std::make_shared<std::string>(std::to_string(key)); },
        [](std::string const& value) { return static_cast<Key>(std::stoul(value)); });
}

TEST_F(TaggedCacheConcurrencyTest, intrusive_mixed_operations_leave_the_counts_consistent)
{
    IntrusiveCache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    runMixedOperations(
        clock,
        cache,
        [](Key key) { return intr_ptr::makeShared<IntrusiveProbe>(static_cast<int>(key)); },
        [](IntrusiveProbe const& probe) { return static_cast<Key>(probe.value); });
}

TEST_F(TaggedCacheConcurrencyTest, a_small_target_size_survives_concurrent_growth)
{
    // With a target size, the expiry age shrinks as the cache grows, from a
    // size that is only approximate while other threads insert.
    Cache cache{"test", 16, kExpiration, clock, journal};

    runMixedOperations(
        clock,
        cache,
        [](Key key) { return std::make_shared<std::string>(std::to_string(key)); },
        [](std::string const& value) { return static_cast<Key>(std::stoul(value)); });
}

TEST_F(TaggedCacheDeathTest, a_callback_that_uses_its_cache_for_the_same_key)
{
    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    EXPECT_DEATH(
        cache.fetchAndModify(1, [&](std::string&) { (void)cache.fetch(1); }),
        "re-entered while holding one of its locks");
}

TEST_F(TaggedCacheDeathTest, a_callback_that_uses_its_cache_for_another_partition)
{
    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};

    // Keys 1 and 2 belong to different partitions. The locks would not
    // collide, and the call would appear to work.
    EXPECT_DEATH(
        cache.fetchAndModify(1, [&](std::string&) { (void)cache.fetch(2); }),
        "re-entered while holding one of its locks");
}

TEST_F(TaggedCacheDeathTest, a_replace_callback_that_uses_its_cache)
{
    Cache cache{"test", kNoTargetSize, kExpiration, clock, journal};
    cache.insert(1, "one");

    auto value = std::make_shared<std::string>("uno");
    EXPECT_DEATH(
        cache.canonicalize(
            1,
            value,
            [&](std::shared_ptr<std::string> const&) {
                (void)cache.size();
                return true;
            }),
        "re-entered while holding one of its locks");
}

}  // namespace xrpl
