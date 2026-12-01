// Copyright (c) 2026, The Xahaud Developers

#pragma once

#include <xrpl/basics/SweepPool.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/random.h>
#include <xrpl/basics/spinlock.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/nodestore/NodeObject.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

namespace xrpl::node_store {

/**
 * A 12-way set-associative cache of NodeObjects.
 *
 * Each set occupies exactly two cache lines. The leading line holds the
 * twelve 16-bit tags, the spinlock byte, the FIFO cursor, and the first
 * four pointers; the trailing line holds the remaining eight pointers.
 *
 * A lookup hashes the key to derive both an index (which identifies the
 * set that the item belongs to), and a 16-bit value, that serves as the
 * in-set tag.
 *
 * The cache stores objects only. It has no internal notion of absent or
 * negative entries. Callers that wish to record an absence should store
 * some kind of sentinel object. This is the purpose of
 * NodeObjectType::Dummy: a type that identifies a NodeObject as a "dummy"
 * used to indicate that there is no object with the given key.
 */
class NodeObjectCache
{
    static constexpr std::size_t kWays = 12;

    struct alignas(64) Set
    {
        // Tags first so the scan stays in the leading line; the lock
        // shares that hot line and the pointers trail, touched only
        // on a tag hit. Exactly two cache lines.
        std::array<std::uint16_t, kWays> tags = {};
        std::atomic<std::uint8_t> lock{0};
        std::uint8_t cursor{0};
        std::array<boost::intrusive_ptr<NodeObject>, kWays> ways = {};
    };

    [[nodiscard]] std::pair<Set&, std::uint16_t>
    bucket(UInt256 const& key) const noexcept
    {
        XRPL_ASSERT(size_ != 0, "xrpl::node_store::NodeObjectCache::bucket : cache is enabled");

        // The key is a cryptographic hash, so we do not need to process
        // it to ensure uniformity. We can keep it simple.
        auto const* kd = key.data();

        // Note that the byte order here is deliberately host-native, so
        // that the compiler can fold the operations down to simple load
        // instructions. This is fine for our purposes: this is internal
        // only and the ordering of bits is irrelevant provided that the
        // result is deterministic.
        std::uint32_t const index = (static_cast<std::uint32_t>(kd[3]) << 24) |
            (static_cast<std::uint32_t>(kd[1]) << 16) | (static_cast<std::uint32_t>(kd[2]) << 8) |
            kd[0];

        return {
            sets_[(index ^ mix_) & (size_ - 1)],
            static_cast<std::uint16_t>((kd[31] << 8) | kd[30])};
    }

    std::unique_ptr<Set[]> sets_;
    std::uint32_t size_ = 0;
    std::uint32_t mix_;

    // The minimum and maximum number of objects the cache can
    // support. The restriction isn't technical; it's meant to
    // prevent excessive memory usage due to misconfiguration.
    static constexpr std::uint32_t kMinObjectCount = 175'000;
    static constexpr std::uint32_t kMaxObjectCount = 25'000'000;

    // The number of consecutive sets that a thread claims at a time while
    // trimming. Claiming them in runs, and not one by one, keeps the threads
    // from contending on the shared cursor for every set. Like the number of
    // sets this is a power of two, so the runs divide the table exactly.
    static constexpr std::size_t kTrimBatch = 64;
    static_assert(std::has_single_bit(kTrimBatch));

    /**
     * Drop every entry of one set that only the cache owns.
     */
    static void
    trim(Set& s)
    {
        // We move intrusive_ptr instances for objects that must be
        // removed into this, so we can release them without having
        // to hold a lock. This does not mean trim runs faster, but
        // it means that individual sets are locked for less time.
        decltype(s.ways) dead;

        {
            Spinlock sl(s.lock);
            std::scoped_lock const lock(sl);

            for (std::size_t j = 0; j < kWays; ++j)
            {
                if (s.ways[j] != nullptr && s.ways[j]->unique())
                    dead[j] = std::move(s.ways[j]);
            }
        }
    }

public:
    /**
     * Construct a cache with the requested approximate capacity.
     *
     * @param size Approximate requested capacity. 0 to disable caching.
     * @param mix The seed to use; 0 means "choose seed randomly".
     */
    NodeObjectCache(beast::Journal, std::uint32_t size, std::uint32_t mix = 0) : mix_(mix)
    {
        while (mix_ == 0)
            mix_ = randInt<std::uint32_t>();

        if (size != 0)
        {
            // We restrict the possible sizes to be powers of two, because
            // of how we calculate and clamp hash values to locate the set
            // that a particular item belongs to.
            size_ = std::bit_floor(
                std::clamp<std::uint32_t>(size, kMinObjectCount, kMaxObjectCount) /
                static_cast<std::uint32_t>(kWays));

            if (size_ != 0)
                sets_ = std::make_unique<Set[]>(size_);
        }
    }

    /**
     * Return the cached object for @p key, or null if not present.
     */
    [[nodiscard]] boost::intrusive_ptr<NodeObject>
    fetch(UInt256 const& key)
    {
        if (size_ != 0)
        {
            auto const [s, tag] = bucket(key);

            Spinlock sl(s.lock);
            std::scoped_lock const lock(sl);

            for (std::size_t i = 0; i < kWays; ++i)
            {
                if (s.tags[i] == tag && s.ways[i] != nullptr && s.ways[i]->key() == key)
                    return s.ways[i];
            }
        }

        return {};
    }

    /**
     * Reconcile @p entry against an existing object with the same key.
     *
     * If no entry exists in the cache for the object, @p entry is
     * inserted and returned.
     *
     * If an entry exists, @p replace is invoked with the cached object
     * and:
     *     - if the result is true, the cached object is replaced with
     *       @p entry, and the function returns @p entry.
     *     - otherwise, @p entry is discarded and the cached object is
     *       returned.
     *
     * @param entry The candidate object; must be non-null.
     * @param replace Predicate consulted on collision; receives the
     *                cached object and returns true to overwrite.
     *
     * @return The canonical pointer to the object.
     */
    template <class Replace>
        requires std::predicate<Replace&, NodeObject const&>
    [[nodiscard]] boost::intrusive_ptr<NodeObject>
    canonicalize(boost::intrusive_ptr<NodeObject> entry, Replace&& replace)
    {
        XRPL_ASSERT(
            entry.get() != nullptr,
            "xrpl::node_store::NodeObjectCache::canonicalize : non-null entry");

        if (size_ != 0)
        {
            auto const [s, tag] = bucket(entry->key());

            // Declared outside the lock, so that whatever it ends up holding
            // is released only after the lock is.
            boost::intrusive_ptr<NodeObject> evicted;

            {
                Spinlock sl(s.lock);
                std::scoped_lock const lock(sl);

                std::size_t empty = kWays;
                std::size_t idle = kWays;

                for (std::size_t i = 0; i < kWays; ++i)
                {
                    if (s.ways[i] == nullptr)
                    {
                        empty = i;
                        continue;
                    }

                    if (s.tags[i] == tag && s.ways[i]->key() == entry->key())
                    {
                        if (replace(*s.ways[i]))
                            evicted = std::exchange(s.ways[i], entry);

                        return s.ways[i];
                    }

                    // We only look for idle slots if we haven't already found
                    // one to avoid doing atomic operations.
                    if (idle == kWays && s.ways[i]->unique())
                        idle = i;
                }

                // Pick a victim to evict: we prefer empty slots over idle slots
                // (to avoid evicting a negative cache entry) and only fall back
                // to FIFO-ish behavior if we have no other option.
                auto const victim = [&]() -> std::size_t {
                    if (empty < kWays)
                        return empty;

                    if (idle < kWays)
                        return idle;

                    if (s.cursor == kWays - 1)
                        return std::exchange(s.cursor, 0);

                    return s.cursor++;
                }();

                evicted = std::exchange(s.ways[victim], entry);
                s.tags[victim] = tag;
            }
        }

        return entry;
    }

    /**
     * Insert @p entry if no entry exists for its key, otherwise return
     * the existing canonical instance.
     *
     * Equivalent to the predicate-taking overload with a never-replace
     * predicate: the cache wins on collision, and @p entry is discarded
     * if a different instance is already stored.
     *
     * @param entry The candidate object; must be non-null.
     *
     * @return The canonical pointer for the entry's key.
     */
    [[nodiscard]] boost::intrusive_ptr<NodeObject>
    canonicalize(boost::intrusive_ptr<NodeObject> entry)
    {
        return canonicalize(std::move(entry), [](NodeObject const&) { return false; });
    }

    /**
     * Best-effort removal of every entry the cache solely owns.
     *
     * Typically invoked periodically (or when under memory pressure) to
     * trim unnecessary items, this walks the sets to find and drop all
     * items that are only referenced by the cache.
     *
     * The walk is shared between the calling thread and the threads of
     * @p pool. Each of them repeatedly claims the next run of sets that
     * nobody has claimed yet, until none are left, so every set is visited
     * exactly once and a thread that falls behind simply claims fewer runs.
     *
     * Destruction of evicted items happens without holding a lock. This
     * minimizes the amount of time that a particular set is locked, and
     * thus, not available for other operations.
     *
     * @note This is safe to call concurrently with any other operation.
     *
     * @param pool The threads that help walk the sets. A pool with no
     *             helpers trims on the calling thread alone.
     */
    void
    trim(SweepPool& pool)
    {
        if (size_ == 0)
            return;

        // The first set that has not been claimed yet.
        std::atomic<std::size_t> next = 0;

        pool.run([this, &next](std::size_t) {
            for (auto begin = next.fetch_add(kTrimBatch, std::memory_order_relaxed); begin < size_;
                 begin = next.fetch_add(kTrimBatch, std::memory_order_relaxed))
            {
                // A run cannot extend past the end of a table that is a
                // multiple of its length, but clamping it costs nothing and
                // keeps this correct if either of them ever changes.
                auto const end = std::min<std::size_t>(begin + kTrimBatch, size_);

                for (auto i = begin; i != end; ++i)
                    trim(sets_[i]);
            }
        });
    }

    /**
     * Best-effort removal of all entries.
     *
     * This walks the sets one at a time, clearing all the items stored
     * in each set and resetting the eviction cursor.
     *
     * @note Because each set has its own lock, we cannot guarantee the
     *       cache will be empty on return, because a concurrent insert
     *       into a set this call has already cleared will survive. The
     *       caller is responsible for preventing insertions while this
     *       operation is in progress.
     */
    void
    clear()
    {
        std::for_each_n(sets_.get(), size_, [](Set& s) {
            decltype(s.ways) dead;

            {
                Spinlock sl(s.lock);
                std::scoped_lock const lock(sl);

                std::swap(dead, s.ways);
                s.tags.fill(0);
                s.cursor = 0;
            }
        });
    }
};

}  // namespace xrpl::node_store
