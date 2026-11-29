#include <xrpl/shamap/FullBelowCache.h>

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/beast/insight/NullCollector.h>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <vector>

namespace xrpl {

using namespace std::chrono_literals;

namespace {

// How long an entry stays valid in these tests.
constexpr std::chrono::seconds kExpiration = 10s;

/**
 * Build a key that lands where the test wants it.
 *
 * The cache selects the line from the first two bytes of a key and uses the
 * third as its tag. The remaining bytes only take part in whole-key
 * comparisons, so `id`, stored at the far end, tells apart keys that share a
 * line and a tag.
 */
UInt256
makeKey(std::uint16_t line, std::uint8_t tag, std::uint32_t id)
{
    UInt256 key;
    auto* const bytes = key.data();
    bytes[0] = static_cast<unsigned char>(line & 0xff);
    bytes[1] = static_cast<unsigned char>(line >> 8);
    bytes[2] = tag;
    bytes[28] = static_cast<unsigned char>(id >> 24);
    bytes[29] = static_cast<unsigned char>(id >> 16);
    bytes[30] = static_cast<unsigned char>(id >> 8);
    bytes[31] = static_cast<unsigned char>(id);
    return key;
}

// A clock that one thread can advance while others read it, which the manual
// clock does not allow.
class SharedClock : public Stopwatch
{
    std::atomic<rep> now_{0};

public:
    [[nodiscard]] time_point
    now() const override
    {
        return time_point{duration{now_.load(std::memory_order_relaxed)}};
    }

    // A negative amount moves the clock backwards, which the manual clock
    // refuses to do.
    void
    advance(std::chrono::seconds amount)
    {
        now_.fetch_add(std::chrono::duration_cast<duration>(amount).count());
    }
};

struct FullBelowCacheTest : public ::testing::Test
{
    TestStopwatch clock;
    FullBelowCache cache{"test", clock, beast::insight::NullCollector::make(), kExpiration};
};

}  // namespace

TEST_F(FullBelowCacheTest, an_unused_cache_is_empty)
{
    EXPECT_EQ(cache.size(), 0);
    EXPECT_EQ(cache.getGeneration(), 1);
    EXPECT_FALSE(cache.touchIfExists(makeKey(1, 2, 3)));

    // Looking a key up does not create the table or an entry.
    EXPECT_EQ(cache.size(), 0);

    // Neither do clear() and reset(), which have nothing to discard yet.
    cache.clear();
    cache.reset();
    EXPECT_EQ(cache.size(), 0);
}

TEST_F(FullBelowCacheTest, an_inserted_key_exists_and_others_do_not)
{
    auto const key = makeKey(100, 7, 1);

    cache.insert(key);
    EXPECT_EQ(cache.size(), 1);
    EXPECT_TRUE(cache.touchIfExists(key));

    // Inserting it again does not add an entry.
    cache.insert(key);
    EXPECT_EQ(cache.size(), 1);

    // Same line and tag, different key: the tag alone is never a hit.
    EXPECT_FALSE(cache.touchIfExists(makeKey(100, 7, 2)));
    // Same line, different tag.
    EXPECT_FALSE(cache.touchIfExists(makeKey(100, 8, 1)));
    // Different line.
    EXPECT_FALSE(cache.touchIfExists(makeKey(101, 7, 1)));

    EXPECT_EQ(cache.size(), 1);
}

TEST_F(FullBelowCacheTest, an_entry_expires_when_it_goes_unused)
{
    auto const key = makeKey(5, 5, 5);
    cache.insert(key);

    // Still valid one second short of the expiration time.
    clock.advance(kExpiration - 1s);
    EXPECT_TRUE(cache.touchIfExists(key));

    // That lookup counted as a use, so the time starts over.
    clock.advance(kExpiration - 1s);
    EXPECT_TRUE(cache.touchIfExists(key));

    // Unused for the whole expiration time: gone, and its slot is free.
    clock.advance(kExpiration);
    EXPECT_FALSE(cache.touchIfExists(key));
    EXPECT_EQ(cache.size(), 0);

    // It stays gone until it is inserted again.
    EXPECT_FALSE(cache.touchIfExists(key));
    cache.insert(key);
    EXPECT_TRUE(cache.touchIfExists(key));
    EXPECT_EQ(cache.size(), 1);
}

TEST_F(FullBelowCacheTest, inserting_an_existing_key_refreshes_it)
{
    auto const key = makeKey(6, 6, 6);
    cache.insert(key);

    clock.advance(kExpiration - 1s);
    cache.insert(key);

    clock.advance(kExpiration - 1s);
    EXPECT_TRUE(cache.touchIfExists(key));
}

TEST_F(FullBelowCacheTest, a_full_line_replaces_the_least_recently_used_entry)
{
    static constexpr std::uint16_t kLine = 0x1234;

    // An expiration time long enough that nothing expires during the test:
    // only the order of use decides what is replaced.
    FullBelowCache cache{"test", clock, beast::insight::NullCollector::make(), 1h};

    // Fill one line, one key per second, so every entry has its own age.
    for (std::uint32_t id = 0; id != FullBelowCache::kWays; ++id)
    {
        cache.insert(makeKey(kLine, static_cast<std::uint8_t>(id), id));
        clock.advance(1s);
    }
    EXPECT_EQ(cache.size(), FullBelowCache::kWays);

    // Use the oldest entry, which makes the second one the oldest.
    EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, 0, 0)));

    // One more key in the same line has to replace something.
    cache.insert(makeKey(kLine, 99, 99));
    EXPECT_EQ(cache.size(), FullBelowCache::kWays);

    EXPECT_FALSE(cache.touchIfExists(makeKey(kLine, 1, 1)));
    EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, 99, 99)));
    EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, 0, 0)));
    for (std::uint32_t id = 2; id != FullBelowCache::kWays; ++id)
        EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, static_cast<std::uint8_t>(id), id)));

    // A key in another line is unaffected by all of this.
    cache.insert(makeKey(kLine + 1, 0, 0));
    EXPECT_EQ(cache.size(), FullBelowCache::kWays + 1);
}

TEST_F(FullBelowCacheTest, an_expired_entry_is_replaced_before_a_live_one)
{
    static constexpr std::uint16_t kLine = 77;

    // One entry that will be left to expire...
    cache.insert(makeKey(kLine, 0, 0));
    clock.advance(kExpiration);

    // ...and enough newer ones to fill the rest of the line.
    for (std::uint32_t id = 1; id != FullBelowCache::kWays; ++id)
        cache.insert(makeKey(kLine, static_cast<std::uint8_t>(id), id));
    EXPECT_EQ(cache.size(), FullBelowCache::kWays);

    // The line is full, but one of its entries is no longer valid: the new
    // key takes that slot and every live entry survives.
    cache.insert(makeKey(kLine, 99, 99));
    EXPECT_EQ(cache.size(), FullBelowCache::kWays);

    EXPECT_FALSE(cache.touchIfExists(makeKey(kLine, 0, 0)));
    EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, 99, 99)));
    for (std::uint32_t id = 1; id != FullBelowCache::kWays; ++id)
        EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, static_cast<std::uint8_t>(id), id)));
}

TEST_F(FullBelowCacheTest, keys_that_share_a_tag_are_told_apart)
{
    static constexpr std::uint16_t kLine = 9;
    static constexpr std::uint8_t kTag = 0xAB;

    // A whole line of keys with one tag between them.
    for (std::uint32_t id = 0; id != FullBelowCache::kWays; ++id)
        cache.insert(makeKey(kLine, kTag, id));

    for (std::uint32_t id = 0; id != FullBelowCache::kWays; ++id)
        EXPECT_TRUE(cache.touchIfExists(makeKey(kLine, kTag, id)));

    EXPECT_FALSE(cache.touchIfExists(makeKey(kLine, kTag, FullBelowCache::kWays)));
}

TEST_F(FullBelowCacheTest, clear_forgets_every_key_and_advances_the_generation)
{
    std::vector<UInt256> keys;
    for (std::uint16_t line = 0; line != 200; ++line)
        keys.push_back(makeKey(line, 1, line));

    for (auto const& key : keys)
        cache.insert(key);
    ASSERT_EQ(cache.size(), keys.size());

    cache.clear();
    EXPECT_EQ(cache.getGeneration(), 2);
    EXPECT_EQ(cache.size(), 0);
    for (auto const& key : keys)
        EXPECT_FALSE(cache.touchIfExists(key));

    // The cache is usable again at once, and counts only what came after.
    cache.insert(keys[0]);
    EXPECT_TRUE(cache.touchIfExists(keys[0]));
    EXPECT_EQ(cache.size(), 1);

    cache.clear();
    EXPECT_EQ(cache.getGeneration(), 3);
    EXPECT_FALSE(cache.touchIfExists(keys[0]));
}

TEST_F(FullBelowCacheTest, reset_forgets_every_key_and_returns_to_the_first_generation)
{
    auto const key = makeKey(3, 3, 3);

    cache.insert(key);
    cache.clear();
    cache.insert(key);
    ASSERT_EQ(cache.getGeneration(), 2);

    cache.reset();
    EXPECT_EQ(cache.getGeneration(), 1);
    EXPECT_EQ(cache.size(), 0);

    // A key from the first generation's lifetime does not come back with it.
    EXPECT_FALSE(cache.touchIfExists(key));
}

TEST(FullBelowCacheClockTest, a_clock_that_goes_backwards_does_not_expire_entries)
{
    SharedClock clock;
    FullBelowCache cache{"test", clock, beast::insight::NullCollector::make(), kExpiration};

    auto const key = makeKey(8, 8, 8);

    clock.advance(100s);
    cache.insert(key);

    // The entry now carries a time later than the clock reports.
    clock.advance(-50s);
    EXPECT_TRUE(cache.touchIfExists(key));

    // It ages normally from there on.
    clock.advance(kExpiration - 1s);
    EXPECT_TRUE(cache.touchIfExists(key));
    clock.advance(kExpiration);
    EXPECT_FALSE(cache.touchIfExists(key));
}

TEST(FullBelowCacheConcurrencyTest, concurrent_use_never_reports_a_key_that_was_not_inserted)
{
    static constexpr int kThreads = 6;
    static constexpr std::uint16_t kSharedLines = 4;
    static constexpr std::uint8_t kNeverInsertedTag = 0xEE;

    SharedClock clock;
    FullBelowCache cache{"test", clock, beast::insight::NullCollector::make(), kExpiration};

    std::atomic<bool> stop{false};
    std::atomic<bool> falseHit{false};
    std::atomic<bool> lostKey{false};

    // Odd while the main thread is inside clear(), and different after every
    // clear. A worker that reads the same even value before and after a pair
    // of calls knows that no clear overlapped them.
    std::atomic<std::uint32_t> clearSequence{0};

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t != kThreads; ++t)
    {
        workers.emplace_back([&, t] {
            // A line only this thread uses, holding fewer keys than fit in
            // it. Nothing can evict them, so until they expire or the cache
            // is cleared each one must be found.
            auto const ownLine = static_cast<std::uint16_t>(1000 + t);

            std::uint32_t x = 2463534242u + static_cast<std::uint32_t>(t);
            while (!stop.load(std::memory_order_relaxed))
            {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;

                // All threads crowd into a few lines with far more keys than
                // fit, so that lookups, insertions and evictions collide.
                auto const line = static_cast<std::uint16_t>(x % kSharedLines);
                auto const tag = static_cast<std::uint8_t>((x >> 8) % 8);
                auto const id = (x >> 16) % 64;

                switch (x % 4)
                {
                    case 0:
                    case 1:
                        cache.insert(makeKey(line, tag, id));
                        break;
                    case 2:
                        cache.touchIfExists(makeKey(line, tag, id));
                        break;
                    default:
                        // Shares lines with real keys, and tags with none.
                        if (cache.touchIfExists(makeKey(line, kNeverInsertedTag, id)))
                            falseHit = true;
                        break;
                }

                auto const before = clearSequence.load();
                auto const own = makeKey(ownLine, static_cast<std::uint8_t>(id % 8), id % 8);
                cache.insert(own);
                auto const found = cache.touchIfExists(own);
                if (!found && before % 2 == 0 && clearSequence.load() == before)
                    lostKey = true;
            }
        });
    }

    // Meanwhile: read the size, and now and then clear the cache.
    for (int round = 0; round != 200; ++round)
    {
        EXPECT_LE(cache.size(), FullBelowCache::kLines * FullBelowCache::kWays);
        if (round % 20 == 19)
        {
            ++clearSequence;
            cache.clear();
            ++clearSequence;
        }
        std::this_thread::sleep_for(1ms);
    }

    stop = true;
    for (auto& worker : workers)
        worker.join();

    EXPECT_FALSE(falseHit);
    EXPECT_FALSE(lostKey);

    // Quiet again. The shared lines can hold no more than they have slots,
    // and each private line holds at most the eight keys its thread used.
    EXPECT_LE(cache.size(), kSharedLines * FullBelowCache::kWays + kThreads * 8);

    // Once everything has gone unused long enough, every lookup misses.
    clock.advance(kExpiration);
    for (std::uint16_t line = 0; line != kSharedLines; ++line)
    {
        for (std::uint8_t tag = 0; tag != 8; ++tag)
        {
            for (std::uint32_t id = 0; id != 64; ++id)
                EXPECT_FALSE(cache.touchIfExists(makeKey(line, tag, id)));
        }
    }
}

}  // namespace xrpl
