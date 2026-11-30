#pragma once

#include <xrpl/basics/NonReentrantMutex.h>
#include <xrpl/basics/SharedWeakCachePointer.h>
#include <xrpl/basics/SharedWeakCachePointer.ipp>  // IWYU pragma: keep
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/contract.h>
#include <xrpl/basics/extract.h>
#include <xrpl/basics/hardened_hash.h>
#include <xrpl/beast/clock/abstract_clock.h>
#include <xrpl/beast/insight/Collector.h>
#include <xrpl/beast/insight/Gauge.h>
#include <xrpl/beast/insight/Hook.h>
#include <xrpl/beast/insight/NullCollector.h>
#include <xrpl/beast/utility/Journal.h>

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

namespace xrpl {

class SweepPool;

namespace detail {

// Replace-policy tags selecting how TaggedCache::canonicalizeImpl resolves a
// collision when the key already exists (defined in TaggedCache.ipp):
//   - ReplaceCached: always replace the cached value with `data`. `data` is
//     never written back and may be const.
//   - ReplaceClient: keep the cached value and write it back into `data` (the
//     client's pointer), which must therefore be writable.
//   - ReplaceDynamically: call the supplied callback to decide per call; `data`
//     is written back when the cached value is kept, so it must be writable.
struct ReplaceCached;
struct ReplaceClient;
struct ReplaceDynamically;

/**
 * Ends the program when a thread that holds a partition lock of a cache
 * goes on to take another lock of the same cache.
 *
 * TaggedCache constructs one of these, naming itself, right before it locks
 * a partition, and destroys it right after it unlocks. A second lock of the
 * same partition would never be granted, and a lock of a different
 * partition could deadlock against a thread doing the same in the opposite
 * order. NonReentrantMutex alone catches only the first of the two, and so
 * only when the keys involved happen to share a partition. This check
 * catches both, every time.
 *
 * A thread may hold partition locks of different caches, nested. The locks
 * are released in the reverse of the order they were taken in, so the
 * caches a thread holds form a stack.
 */
class CacheReentryCheck
{
public:
    explicit CacheReentryCheck(void const* cache)
    {
        for (std::size_t i = 0; i != held.depth && i != held.caches.size(); ++i)
        {
            if (held.caches[i] == cache)
                logicError("xrpl::TaggedCache : re-entered while holding one of its locks");
        }

        // Nesting deeper than the stack is not expected. If it happens,
        // the caches beyond its end go unchecked.
        if (held.depth < held.caches.size())
            held.caches[held.depth] = cache;
        ++held.depth;
    }

    ~CacheReentryCheck()
    {
        --held.depth;
    }

    CacheReentryCheck(CacheReentryCheck const&) = delete;

    CacheReentryCheck&
    operator=(CacheReentryCheck const&) = delete;

private:
    struct Held
    {
        std::array<void const*, 8> caches;
        std::size_t depth;
    };

    // The caches the calling thread holds a lock of, innermost last.
    static inline constinit thread_local Held held{};
};

}  // namespace detail

/**
 * Map/cache combination.
 * This class implements a cache and a map. The cache keeps objects alive
 * in the map. The map allows multiple code paths that reference objects
 * with the same tag to get the same actual object.
 *
 * So long as data is in the cache, it will stay in memory.
 * If it stays in memory even after it is ejected from the cache,
 * the map will track it.
 *
 * The cache is split into kPartitions partitions, each with a lock of its
 * own. An operation on a key locks only the partition the key belongs to,
 * so operations on keys in different partitions do not wait for each other.
 * An operation on the whole cache, such as size(), getKeys(), clear() or
 * sweep(), visits the partitions one at a time. What it reports is therefore
 * not a picture of the cache at any single moment.
 *
 * A thread never holds more than one lock of a cache. The cache keeps to
 * that itself, and it never destroys a cached object while it holds a lock,
 * so the destructor of an object is free to use the cache the object was in.
 * The only foreign code that runs under a lock is a callback given to
 * canonicalize() or fetchAndModify(). Such a callback must not use the
 * cache it was given to; doing so ends the program with a logicError().
 *
 * @note Callers must not modify data objects that are stored in the cache
 *       unless they hold their own lock over all cache operations.
 *
 * @tparam Mutex The type of the partition locks. It does not need to be
 *         recursive.
 */
template <
    class Key,
    class T,
    class SharedWeakUnionPointerType = SharedWeakCachePointer<T>,
    class SharedPointer = std::shared_ptr<T>,
    class Hash = HardenedHash<>,
    class KeyEqual = std::equal_to<Key>,
    class Mutex = NonReentrantMutex>
class TaggedCache
{
public:
    using MutexType = Mutex;
    using key_type = Key;
    using mapped_type = T;
    using ClockType = beast::AbstractClock<std::chrono::steady_clock>;
    using SharedWeakComboPointerType = SharedWeakUnionPointerType;
    using SharedPointerType = SharedPointer;

public:
    TaggedCache(
        std::string const& name,
        int size,
        ClockType::duration expiration,
        ClockType& clock,
        beast::Journal journal,
        beast::insight::Collector::Ptr const& collector = beast::insight::NullCollector::make());

    TaggedCache(TaggedCache const&) = delete;

    TaggedCache&
    operator=(TaggedCache const&) = delete;

public:
    /**
     * Return the clock associated with the cache.
     */
    ClockType&
    clock();

    /**
     * Returns the number of items in the container.
     */
    std::size_t
    size() const;

    int
    getCacheSize() const;

    int
    getTrackSize() const;

    float
    getHitRate();

    void
    clear();

    void
    reset();

    using SweptPointersVector = std::vector<SharedWeakUnionPointerType>;

    /**
     * The number of partitions the cache is split into.
     *
     * Each partition has its own lock, so this is how finely the cache is
     * locked. It is also the granularity of a sweep, which hands whole
     * partitions to the threads taking part. It is a constant, and a power
     * of two, so that the layout of a cache does not depend on the machine
     * it runs on and a partition is selected with a mask.
     */
    static constexpr std::size_t kPartitions = 64;

    /**
     * The number of entries below which a sweep stays on the calling thread.
     *
     * Walking a cache this small takes about as long as waking the pool.
     */
    static constexpr std::size_t kSweepParallelThreshold = 10'000;

    /**
     * Remove expired entries.
     *
     * The partitions are divided among the threads of `pool` and the
     * calling thread, unless the cache holds fewer than
     * kSweepParallelThreshold entries, in which case the pool is left alone.
     * Each thread locks one partition at a time, and only for as long as it
     * takes to walk it, so the rest of the cache stays available throughout.
     * What a thread removes it destroys after it has unlocked the partition.
     *
     * @param pool The threads that help with the walk.
     */
    void
    sweep(SweepPool& pool);

    /**
     * Remove expired entries, using only the calling thread.
     */
    void
    sweep();

    bool
    del(key_type const& key, bool valid);

private:
    // Selects the `data` parameter type of canonicalizeImpl from the replace
    // policy: const for detail::ReplaceCached (never written back), otherwise
    // writable.
    template <typename Policy>
    using CanonicalizeClientPointerType = std::conditional_t<
        std::is_same_v<detail::ReplaceCached, Policy>,
        SharedPointerType const&,
        SharedPointerType&>;

    /**
     * Shared implementation of the canonicalize family.
     *
     * `policy` selects how a collision is resolved when `key` already exists:
     * detail::ReplaceCached, detail::ReplaceClient or
     * detail::ReplaceDynamically. For ReplaceDynamically `replaceCallback` is
     * invoked with the existing strong pointer and returns whether to replace
     * the cached value with `data`; for the tag policies it is unused.
     */
    template <class Policy, class Callback = std::nullptr_t>
    bool
    canonicalizeImpl(
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        Policy policy,
        Callback&& replaceCallback = nullptr);

public:
    /**
     * Replace aliased objects with originals.
     *
     * Due to concurrency it is possible for two separate objects with
     * the same content and referring to the same unique "thing" to exist.
     * This routine eliminates the duplicate and performs a replacement
     * on the callers shared pointer if needed.
     *
     * `replaceCallback` is a callable taking the existing strong pointer and
     * returning whether to replace the cached value with `data` (true) or to
     * keep the cached value and write it back into `data` (false). Because the
     * write-back case mutates `data`, `data` must be writable.
     *
     * @param key The key corresponding to the object
     * @param data A shared pointer to the data corresponding to the object.
     * @param replaceCallback A callable (existing strong pointer -> bool). It
     *        runs under the lock of the partition `key` belongs to and must
     *        not use this cache.
     *
     * @return `true` if an existing live entry was found and used; `false` if a new entry was
     *         inserted or an expired tracked entry was re-cached.
     */
    template <class Callback>
    bool
    canonicalize(key_type const& key, SharedPointerType& data, Callback&& replaceCallback);

    /**
     * Insert/update the canonical entry for `key`, always replacing the
     * cached value with `data`.
     *
     * If an entry already exists for `key`, the cached value is unconditionally
     * replaced with `data`; otherwise `data` is inserted. `data` is never
     * written back, so it may be const.
     *
     * @param key The key corresponding to the object.
     * @param data A shared pointer to the data corresponding to the object.
     *
     * @return `true` if an existing live entry was found and used; `false` if a new entry was
     *         inserted or an expired tracked entry was re-cached.
     */
    bool
    canonicalizeReplaceCache(key_type const& key, SharedPointerType const& data);

    /**
     * Insert the canonical entry for `key`, keeping any existing cached value.
     *
     * If an entry already exists for `key`, the cached value is kept and
     * written back into `data` so the caller ends up with the canonical
     * object; otherwise `data` is inserted. Because `data` may be overwritten
     * it must be writable.
     *
     * @param key The key corresponding to the object.
     * @param data A shared pointer to the data corresponding to the object;
     *             updated to the canonical value when one already exists.
     *
     * @return `true` if an existing live entry was found and used; `false` if a new entry was
     *         inserted or an expired tracked entry was re-cached.
     */
    bool
    canonicalizeReplaceClient(key_type const& key, SharedPointerType& data);

    SharedPointerType
    fetch(key_type const& key);

    /**
     * Insert the element into the container.
     * If the key already exists, nothing happens.
     * @return `true` If the element was inserted
     */
    template <class ReturnType = bool>
    auto
    insert(key_type const& key, T const& value) -> ReturnType;

    // VFALCO NOTE It looks like this returns a copy of the data in
    //             the output parameter 'data'. This could be expensive.
    //             Perhaps it should work like standard containers, which
    //             simply return an iterator.
    //
    bool
    retrieve(key_type const& key, T& data);

    std::vector<key_type>
    getKeys() const;

    // CachedSLEs functions.
    /**
     * Returns the fraction of cache hits.
     */
    double
    rate() const;

    /**
     * Fetch an item from the cache.
     * If the digest was not found, Handler
     * will be called with this signature:
     *     SLE::const_pointer(void)
     */
    template <class Handler>
    SharedPointerType
    fetch(key_type const& digest, Handler const& h);
    // End CachedSLEs functions.

    /**
     * Fetch or create an entry and execute a callback while holding the lock.
     *
     * The entry for the given key is fetched from the cache or created if it
     * doesn't exist. The callback is then invoked with a reference to the
     * entry while the lock of the partition the key belongs to is still
     * held, allowing safe modification of the cached object.
     *
     * @param key The key to fetch or create
     * @param callback Function to call with the entry under lock. It must
     *                 not use this cache. Signature: void(T&)
     */
    template <class Callback>
    void
    fetchAndModify(key_type const& key, Callback&& callback);

private:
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

    class Entry
    {
    public:
        SharedWeakComboPointerType ptr;
        ClockType::time_point lastAccess;

        Entry(ClockType::time_point const& lastAccess, SharedPointerType const& ptr)
            : ptr(ptr), lastAccess(lastAccess)
        {
        }

        [[nodiscard]] bool
        isWeak() const
        {
            if (!ptr)
                return true;
            return ptr.isWeak();
        }
        [[nodiscard]] bool
        isCached() const
        {
            return ptr && ptr.isStrong();
        }
        [[nodiscard]] bool
        isExpired() const
        {
            return ptr.expired();
        }
        SharedPointerType
        lock()
        {
            return ptr.lock();
        }
        void
        touch(ClockType::time_point const& now)
        {
            lastAccess = now;
        }
    };

    using MapType = HardenedHashMap<key_type, Entry, Hash, KeyEqual>;

    static_assert(std::has_single_bit(kPartitions));

    /**
     * One partition of the cache, and everything its lock protects.
     *
     * Partitions do not share cache lines, so that threads working on
     * different partitions do not slow each other down.
     */
    struct alignas(64) Partition
    {
        MutexType mutable mutex;

        // Every entry the partition tracks, strongly or weakly held.
        MapType map;

        // The number of entries that are strongly held.
        int cacheCount{0};

        std::uint64_t hits{0};
        std::uint64_t misses{0};
    };

    /**
     * Ownership of the lock of one partition, and the way to its contents.
     *
     * Nothing reaches into a partition except through one of these, which
     * the lockFor() and lockPartition() functions hand out.
     *
     * @tparam P `Partition`, or `Partition const` for read access.
     */
    template <class P>
    class BasicLockedPartition
    {
    public:
        BasicLockedPartition(TaggedCache const& cache, P& partition)
            : check_(&cache), lock_(partition.mutex), partition_(partition)
        {
        }

        P*
        operator->() const
        {
            return &partition_;
        }

    private:
        // Constructed first and destroyed last: the check comes before the
        // attempt to lock, which may otherwise never return.
        detail::CacheReentryCheck check_;
        std::scoped_lock<MutexType> lock_;
        P& partition_;
    };

    using LockedPartition = BasicLockedPartition<Partition>;
    using ConstLockedPartition = BasicLockedPartition<Partition const>;

    /**
     * Lock the partition that `key` belongs to.
     */
    [[nodiscard]] LockedPartition
    lockFor(key_type const& key)
    {
        return {*this, partitions_[extract(key) & (kPartitions - 1)]};
    }

    /**
     * Lock a partition by its index, to visit every partition in turn.
     */
    [[nodiscard]] LockedPartition
    lockPartition(std::size_t index)
    {
        return {*this, partitions_[index]};
    }

    [[nodiscard]] ConstLockedPartition
    lockPartition(std::size_t index) const
    {
        return {*this, partitions_[index]};
    }

    /**
     * A pointer that an operation took out of a partition, or out of the
     * hands of its caller, and that may be the last one to its object.
     *
     * It is declared before the partition lock is taken, so that it is
     * destroyed after the lock has been released and no object is ever
     * destroyed under a lock. No operation displaces more than one pointer.
     */
    using Discarded = std::optional<SharedWeakUnionPointerType>;

    /**
     * The counts of every partition, added up.
     */
    struct Totals
    {
        std::size_t trackCount{0};
        int cacheCount{0};
        std::uint64_t hits{0};
        std::uint64_t misses{0};
    };

    /**
     * Add up the counts of the partitions, locking one at a time.
     */
    [[nodiscard]] Totals
    totals() const;

    /**
     * The body of the canonicalize family, for a caller that holds the lock
     * of the partition `key` belongs to.
     *
     * @param partition The locked partition.
     * @param discarded Receives the pointer this call displaces, if any.
     */
    template <class Policy, class Callback = std::nullptr_t>
    bool
    canonicalizeImpl(
        LockedPartition& partition,
        Discarded& discarded,
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        Policy policy,
        Callback&& replaceCallback = nullptr);

    /**
     * Look `key` up in a locked partition, reviving a weakly held entry.
     *
     * @param partition The locked partition `key` belongs to.
     * @param discarded Receives the pointer of an expired entry, if one was
     *        erased.
     * @return The object, or null if the cache does not have it.
     */
    SharedPointerType
    initialFetch(LockedPartition& partition, Discarded& discarded, key_type const& key);

    void
    collectMetrics();

    /**
     * Sweep one locked partition on the calling thread.
     *
     * @param whenExpire Strongly held entries whose last access is not after
     *        this time leave the cache.
     * @param partition The locked partition to sweep.
     * @param stuffToSweep Receives a pointer to every object that leaves the
     *        cache or the map, so that the caller can destroy them after it
     *        has released the lock.
     */
    void
    sweepHelper(
        ClockType::time_point const& whenExpire,
        LockedPartition& partition,
        SweptPointersVector& stuffToSweep);

    /**
     * The body of both sweep() overloads.
     *
     * @param pool The threads to share the walk with, or null to stay on the
     *        calling thread.
     */
    void
    sweepImpl(SweepPool* pool);

    beast::Journal journal_;
    ClockType& clock_;

    // Used for logging
    std::string name_;

    // Desired number of cache entries (0 = ignore)
    int const targetSize_;

    // Desired maximum cache age
    ClockType::duration const targetAge_;

    std::array<Partition, kPartitions> partitions_;

    // Declared last: the collector may run the hook from another thread as
    // soon as it exists, and until it is gone, and the hook reads the
    // partitions.
    Stats stats_;
};

}  // namespace xrpl
