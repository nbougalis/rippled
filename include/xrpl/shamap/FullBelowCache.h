#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>
#include <xrpl/basics/spinlock.h>
#include <xrpl/beast/insight/Collector.h>
#include <xrpl/beast/insight/Gauge.h>
#include <xrpl/beast/insight/Hook.h>
#include <xrpl/beast/insight/NullCollector.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>

namespace xrpl {

/**
 * Remembers which tree keys have all descendants resident.
 *
 * The cache is a fixed table which helps to optimize the process of acquiring
 * a complete tree.
 *
 * - The table is an array of kLines lines of kWays entries each. The first
 *   two bytes of a key select its line; the third is kept as a one byte tag,
 *   so a lookup usually compares whole keys only when the key is present.
 *
 * - An entry is valid until it has gone unused for the expiration time. That
 *   is checked when the key is looked up, so nothing has to walk the table to
 *   expire entries.
 *
 * - Inserting into a full line overwrites the entry that was used least
 *   recently. The cache may therefore forget a key early. It never reports a
 *   key that was not inserted, because a hit always compares the whole key.
 *
 * - Each line has its own spinlock, held only while that one line is scanned.
 *
 * Forgetting a key is safe: the caller then walks a subtree it could have
 * skipped. Reporting a key that is not full below would not be, which is why
 * the table stores whole keys.
 *
 * Keys are expected to be uniformly distributed, as node hashes are.
 */
class FullBelowCache
{
public:
    using key_type = UInt256;
    using ClockType = Stopwatch;

    /**
     * The number of lines in the table.
     */
    static constexpr std::size_t kLines = 65536;

    /**
     * The number of entries in a line.
     */
    static constexpr std::size_t kWays = 16;

    /**
     * Construct the cache.
     *
     * @param name A label for stats reporting.
     * @param clock The clock entries are aged against.
     * @param collector The collector to use for reporting stats.
     * @param expiration How long an entry stays valid after it was last used.
     */
    FullBelowCache(
        std::string const& name,
        ClockType& clock,
        beast::insight::Collector::Ptr const& collector = beast::insight::NullCollector::make(),
        std::chrono::seconds expiration = std::chrono::minutes{2})
        : clock_(clock)
        , start_(clock.now())
        , expiration_(toStamp(expiration.count()))
        , stats_(name, [this] { collectMetrics(); }, collector)
    {
    }

    FullBelowCache(FullBelowCache const&) = delete;
    FullBelowCache&
    operator=(FullBelowCache const&) = delete;

    /**
     * Return the clock associated with the cache.
     */
    ClockType&
    clock()
    {
        return clock_;
    }

    /**
     * Return the number of entries the table holds.
     *
     * Entries that have expired but whose slot has not been reused yet are
     * included. The table is read without locking, so under concurrent use
     * the result is a recent total and not a snapshot of one instant.
     *
     * Thread safety:
     *     Safe to call from any thread.
     */
    [[nodiscard]] std::size_t
    size() const noexcept
    {
        std::size_t total = 0;

        if (auto const* const lines = lines_.load(std::memory_order_acquire))
        {
            auto const epoch = epoch_.load();

            for (std::size_t i = 0; i != kLines; ++i)
            {
                if (lines[i].epoch.load(std::memory_order_relaxed) == epoch)
                    total += lines[i].occupied.load(std::memory_order_relaxed);
            }
        }
        return total;
    }

    /**
     * Refresh the last access time of an item, if it exists.
     *
     * A key that has not been used for the expiration time does not exist.
     *
     * Thread safety:
     *     Safe to call from any thread.
     * @param key The key to refresh.
     * @return `true` If the key exists.
     */
    bool
    touchIfExists(key_type const& key)
    {
        auto* const lines = lines_.load(std::memory_order_acquire);

        if (lines == nullptr)
            return false;

        auto const now = currentStamp();

        Line& line = lines[lineOf(key)];
        Spinlock lock(line.lock);
        std::lock_guard const guard(lock);

        sync(line);

        if (auto const i = find(line, key); i != kWays)
        {
            if (!isExpired(line.stamps[i], now))
            {
                // Within one second of the previous use the stamp is already
                // right, and not writing it leaves its cache line clean.
                if (line.stamps[i] != now)
                    line.stamps[i] = now;
                bump(line.hits);
                return true;
            }

            // Expired: free the slot, so an insertion does not have to evict
            // a live entry while this one is still in the way.
            line.stamps[i] = kEmpty;
            line.occupied.store(
                line.occupied.load(std::memory_order_relaxed) - 1, std::memory_order_relaxed);
        }

        bump(line.misses);
        return false;
    }

    /**
     * Insert a key into the cache.
     *
     * If the key already exists, the last access time will still
     * be refreshed. If the key's line is full, the entry in it that was used
     * least recently is replaced.
     *
     * Thread safety:
     *     Safe to call from any thread.
     * @param key The key to insert.
     */
    void
    insert(key_type const& key)
    {
        auto* const lines = allocate();
        auto const now = currentStamp();

        Line& line = lines[lineOf(key)];
        Spinlock lock(line.lock);
        std::lock_guard const guard(lock);

        sync(line);

        if (auto const i = find(line, key); i != kWays)
        {
            line.stamps[i] = now;
            return;
        }

        // An empty slot has the smallest stamp there is, and an expired entry
        // has a smaller stamp than a live one. So the slot with the smallest
        // stamp is an empty one if there is any, else an expired one if there
        // is any, else the entry that was used least recently.
        auto const slot =
            static_cast<std::size_t>(std::ranges::min_element(line.stamps) - line.stamps.begin());

        if (line.stamps[slot] == kEmpty)
        {
            line.occupied.store(
                line.occupied.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        }

        line.tags[slot] = tagOf(key);
        line.stamps[slot] = now;
        line.keys[slot] = key;
    }

    /**
     * generation determines whether cached entry is valid
     */
    std::uint32_t
    getGeneration() const
    {
        return gen_;
    }

    /**
     * Forget every key and move to the next generation.
     *
     * This does not touch the table: each line notices, the next time it is
     * used, that it was filled before the call and discards its contents.
     *
     * Thread safety:
     *     Safe to call from any thread.
     */
    void
    clear()
    {
        ++epoch_;
        ++gen_;
    }

    /**
     * Forget every key and return to the first generation.
     *
     * Thread safety:
     *     Safe to call from any thread.
     */
    void
    reset()
    {
        ++epoch_;
        gen_ = 1;
    }

private:
    // The stamp of a slot that holds no entry. Real stamps start at 1.
    static constexpr std::uint32_t kEmpty = 0;

    /**
     * One line of the table: kWays entries that share a lock.
     *
     * The first cache line holds everything a lookup needs to decide whether
     * the key can be here at all: the lock and the tags. The stamps fill the
     * second cache line and the keys the remaining eight, so a lookup that
     * matches no tag reads one cache line, and one that finds its key three.
     *
     * The lock shares a cache line with the tags on purpose: taking it brings
     * in the very line the scan reads next. Lines are aligned so that no two
     * of them share one.
     *
     * Everything but the lock is written only with the lock held. The fields
     * that size() and collectMetrics() read without the lock are atomic for
     * that reason alone, and are updated with a plain load and store.
     */
    struct alignas(64) Line
    {
        std::atomic<std::uint32_t> lock{0};

        // The value of epoch_ when this line was last used. If it differs
        // from the current one, the contents predate a clear() or reset().
        std::atomic<std::uint32_t> epoch{0};

        std::atomic<std::uint32_t> hits{0};
        std::atomic<std::uint32_t> misses{0};

        // The number of slots whose stamp is not kEmpty.
        std::atomic<std::uint8_t> occupied{0};

        std::array<std::uint8_t, kWays> tags{};

        // When each entry was last used, in seconds since the cache was
        // constructed plus one, or kEmpty.
        alignas(64) std::array<std::uint32_t, kWays> stamps{};

        std::array<key_type, kWays> keys{};
    };

    static_assert(std::has_single_bit(kLines) && kLines <= 65'536, "two key bytes select the line");

    [[nodiscard]] static std::size_t
    lineOf(key_type const& key) noexcept
    {
        auto const* const bytes = key.data();
        return (std::size_t{bytes[0]} | (std::size_t{bytes[1]} << 8)) & (kLines - 1);
    }

    [[nodiscard]] static std::uint8_t
    tagOf(key_type const& key) noexcept
    {
        return key.data()[2];
    }

    // Clamps a number of seconds to what a stamp can hold.
    [[nodiscard]] static std::uint32_t
    toStamp(std::chrono::seconds::rep seconds) noexcept
    {
        using Limits = std::numeric_limits<std::uint32_t>;
        return static_cast<std::uint32_t>(
            std::clamp<std::chrono::seconds::rep>(seconds, 0, Limits::max() - 1));
    }

    /**
     * The current time as a stamp: whole seconds since the cache was
     * constructed, plus one so that kEmpty never denotes a time.
     *
     * Thirty two bits of seconds cover 136 years.
     */
    [[nodiscard]] std::uint32_t
    currentStamp() const
    {
        auto const elapsed =
            std::chrono::duration_cast<std::chrono::seconds>(clock_.now() - start_).count();
        return toStamp(elapsed) + 1;
    }

    [[nodiscard]] bool
    isExpired(std::uint32_t stamp, std::uint32_t now) const noexcept
    {
        // A stamp later than now can only come from a clock that went
        // backwards, which the manual clocks in tests can do. Treat it as
        // just used.
        auto const unused = now > stamp ? now - stamp : 0;
        return unused >= expiration_;
    }

    // Counters are only ever written with the line's lock held, so a plain
    // load and store is enough; atomic only for the unlocked readers.
    static void
    bump(std::atomic<std::uint32_t>& counter) noexcept
    {
        counter.store(counter.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    }

    /**
     * Discard the contents of a line that predate the last clear() or reset().
     *
     * The caller holds the line's lock.
     */
    void
    sync(Line& line) const noexcept
    {
        auto const epoch = epoch_.load();
        if (line.epoch.load(std::memory_order_relaxed) == epoch)
            return;

        line.stamps.fill(kEmpty);
        line.occupied.store(0, std::memory_order_relaxed);
        line.epoch.store(epoch, std::memory_order_relaxed);
    }

    /**
     * Find a key in a line.
     *
     * The caller holds the line's lock.
     *
     * @return The slot holding the key, or kWays if the line does not hold it.
     */
    [[nodiscard]] static std::size_t
    find(Line const& line, key_type const& key) noexcept
    {
        static_assert(kWays <= 32, "find() collects tag matches in a 32 bit mask");

        // Collect the slots whose tag matches first.
        std::uint32_t candidates = [&line, tag = tagOf(key)] {
            std::uint32_t mask = 0;
            std::uint32_t bit = 1;

            // This is written without an early exit or branches, so that the
            // compiler can vectorize it, and to make the slot index, that is
            // used below, depend on the tags as data; this means that no key
            // or stamp gets read, even speculatively, before the tags are.
            for (auto const candidate : line.tags)
            {
                mask |= (candidate == tag) ? bit : 0;
                bit <<= 1;
            }

            return mask;
        }();

        // We need to perform a whole-key comparison against candidates, since
        // a matching tag does not prove anything: an empty slot keeps its old
        // tag, and different keys can share the same tag.
        while (candidates != 0)
        {
            // The lowest set bit is the next slot to check.
            auto const i = static_cast<std::size_t>(std::countr_zero(candidates));

            if (line.stamps[i] != kEmpty && line.keys[i] == key)
                return i;

            // Clear that bit and move on.
            candidates &= candidates - 1;
        }

        return kWays;
    }

    /**
     * Return the table, creating it on the first call.
     *
     * The table is 40 MB and creating it writes all of it. Deferring that to
     * the first insertion keeps a cache that is never used free: most tests
     * that build a whole application never acquire a tree.
     */
    [[nodiscard]] Line*
    allocate()
    {
        if (auto* const lines = lines_.load(std::memory_order_acquire)) [[likely]]
            return lines;

        auto storage = std::make_unique<Line[]>(kLines);

        if (Line* lines = nullptr; !lines_.compare_exchange_strong(
                lines, storage.get(), std::memory_order_release, std::memory_order_acquire))
        {
            // We raced with another thread to allocate the table and we
            // lose; lines now points to the winning thread's memory and
            // it is safe to return it. Our own memory will be freed.
            return lines;
        }

        storage_ = std::move(storage);

        return storage_.get();
    }

    void
    collectMetrics()
    {
        stats_.size.set(size());

        std::uint64_t hits = 0;
        std::uint64_t misses = 0;

        if (auto const* const lines = lines_.load(std::memory_order_acquire))
        {
            for (std::size_t i = 0; i != kLines; ++i)
            {
                hits += lines[i].hits.load(std::memory_order_relaxed);
                misses += lines[i].misses.load(std::memory_order_relaxed);
            }
        }

        beast::insight::Gauge::value_type hitRate(0);
        if (auto const total = hits + misses; total != 0)
            hitRate = (hits * 100) / total;
        stats_.hitRate.set(hitRate);
    }

    struct Stats
    {
        template <class Handler>
        Stats(
            std::string const& prefix,
            Handler const& handler,
            beast::insight::Collector::Ptr const& collector)
            : hook(collector->makeHook(handler))
            , size(collector->makeGauge(prefix, "size"))
            , hitRate(collector->makeGauge(prefix, "hit_rate"))
        {
        }

        beast::insight::Hook hook;
        beast::insight::Gauge size;
        beast::insight::Gauge hitRate;
    };

    // The storage for our internal table; null until the first insertion.
    std::unique_ptr<Line[]> storage_;

    ClockType& clock_;

    // The time stamps are measured from.
    ClockType::time_point const start_;

    // How long an entry stays valid after its last use, in seconds.
    std::uint32_t const expiration_;

    // Incremented by clear() and reset(). A line filled under an earlier
    // value is empty. Unlike gen_, this never goes back. It starts at zero
    // to match a newly created line.
    std::atomic<std::uint32_t> epoch_{0};

    std::atomic<std::uint32_t> gen_{1};

    // How we access the table, internally.
    std::atomic<Line*> lines_{nullptr};

    // Declared last: its hook calls collectMetrics() from the collector's
    // thread, so it must be destroyed before the table it reads.
    Stats stats_;
};

}  // namespace xrpl
