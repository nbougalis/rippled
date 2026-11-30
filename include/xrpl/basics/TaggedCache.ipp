#pragma once

#include <xrpl/basics/IntrusivePointer.ipp>
#include <xrpl/basics/Log.h>  // IWYU pragma: keep
#include <xrpl/basics/SweepPool.h>
#include <xrpl/basics/TaggedCache.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace xrpl {

namespace detail {

// Replace-policy tags selecting how TaggedCache::canonicalizeImpl resolves a
// collision when the key already exists:
//   - ReplaceCached: always replace the cached value with `data`. `data` is
//     never written back and may be const.
//   - ReplaceClient: keep the cached value and write it back into `data` (the
//     client's pointer), which must therefore be writable.
//   - ReplaceDynamically: call the supplied callback to decide per call; `data`
//     is written back when the cached value is kept, so it must be writable.
struct ReplaceCached
{
};

struct ReplaceClient
{
};

struct ReplaceDynamically
{
};

}  // namespace detail

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    TaggedCache(
        std::string const& name,
        int size,
        ClockType::duration expiration,
        ClockType& clock,
        beast::Journal journal,
        beast::insight::Collector::Ptr const& collector)
    : journal_(journal)
    , clock_(clock)
    , name_(name)
    , targetSize_(size)
    , targetAge_(expiration)
    , stats_(name, [this] { collectMetrics(); }, collector)
{
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline auto
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::clock()
    -> ClockType&
{
    return clock_;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline auto
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::totals()
    const -> Totals
{
    Totals result;

    for (std::size_t p = 0; p != kPartitions; ++p)
    {
        auto const partition = lockPartition(p);
        result.trackCount += partition->map.size();
        result.cacheCount += partition->cacheCount;
        result.hits += partition->hits;
        result.misses += partition->misses;
    }

    return result;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline std::size_t
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::size() const
{
    return totals().trackCount;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline int
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getCacheSize() const
{
    return totals().cacheCount;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline int
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    getTrackSize() const
{
    return static_cast<int>(totals().trackCount);
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline float
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::getHitRate()
{
    auto const counts = totals();
    auto const total = static_cast<float>(counts.hits + counts.misses);
    return counts.hits * (100.0f / std::max(1.0f, total));
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::clear()
{
    for (std::size_t p = 0; p != kPartitions; ++p)
    {
        // Receives the entries under the lock and destroys them after it.
        MapType entries;

        auto partition = lockPartition(p);
        partition->map.swap(entries);
        partition->cacheCount = 0;
    }
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::reset()
{
    for (std::size_t p = 0; p != kPartitions; ++p)
    {
        // Receives the entries under the lock and destroys them after it.
        MapType entries;

        auto partition = lockPartition(p);
        partition->map.swap(entries);
        partition->cacheCount = 0;
        partition->hits = 0;
        partition->misses = 0;
    }
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::sweep(
    SweepPool& pool)
{
    sweepImpl(&pool);
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::sweep()
{
    sweepImpl(nullptr);
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::sweepImpl(
    SweepPool* pool)
{
    ClockType::time_point const now(clock_.now());
    ClockType::time_point whenExpire;

    auto const start = std::chrono::steady_clock::now();

    // The partitions are counted one at a time, so the size is off by
    // whatever other threads add or remove meanwhile. It only scales the age
    // at which entries expire and decides whether to wake the pool.
    auto const size = totals().trackCount;

    if (targetSize_ == 0 || (static_cast<int>(size) <= targetSize_))
    {
        whenExpire = now - targetAge_;
    }
    else
    {
        whenExpire = now - (targetAge_ * targetSize_ / size);

        ClockType::duration const minimumAge(std::chrono::seconds(1));
        if (whenExpire > (now - minimumAge))
            whenExpire = now - minimumAge;

        JLOG(journal_.trace()) << name_ << " is growing fast " << size << " of " << targetSize_
                               << " aging at " << (now - whenExpire).count() << " of "
                               << targetAge_.count();
    }

    // Each participant claims whole partitions until none are left, so no
    // partition is visited twice. It locks the partition it claimed, sweeps
    // it, unlocks it, and only then destroys what the sweep removed. At any
    // time, then, each participant holds at most one lock, and the rest of
    // the cache is available to other threads.
    std::atomic<std::size_t> next{0};

    auto const sweepPartitions = [&](std::size_t) {
        for (;;)
        {
            auto const p = next.fetch_add(1, std::memory_order_relaxed);
            if (p >= kPartitions)
                break;

            SweptPointersVector stuffToSweep;

            auto partition = lockPartition(p);
            sweepHelper(whenExpire, partition, stuffToSweep);
        }
    };

    if (pool != nullptr && size >= kSweepParallelThreshold)
    {
        pool->run(sweepPartitions);
    }
    else
    {
        sweepPartitions(0);
    }

    JLOG(journal_.debug()) << name_ << " TaggedCache sweep duration "
                           << std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - start)
                                  .count()
                           << "ms";
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::del(
    key_type const& key,
    bool valid)
{
    // Remove from cache, if !valid, remove from map too. Returns true if removed from cache
    Discarded discarded;

    auto partition = lockFor(key);

    auto const cit = partition->map.find(key);

    if (cit == partition->map.end())
        return false;

    Entry& entry = cit->second;

    bool const wasCached = entry.isCached();

    if (wasCached)
        --partition->cacheCount;

    // An object that only the cache holds would be gone the moment its entry
    // turned weak, so its entry goes as well.
    bool const unreferenced = wasCached ? entry.ptr.useCount() <= 1 : entry.isExpired();

    if (!valid || unreferenced)
    {
        discarded.emplace(std::move(entry.ptr));
        partition->map.erase(cit);
    }
    else if (wasCached)
    {
        // Others hold the object too. A second strong pointer keeps it alive
        // while the entry turns weak, in case they all let go of it just now.
        discarded.emplace(entry.ptr);
        entry.ptr.convertToWeak();
    }

    return wasCached;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Policy, class Callback>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeImpl(
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        Policy policy,
        Callback&& replaceCallback)
{
    Discarded discarded;

    auto partition = lockFor(key);
    return canonicalizeImpl(
        partition, discarded, key, data, policy, std::forward<Callback>(replaceCallback));
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Policy, class Callback>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeImpl(
        LockedPartition& partition,
        Discarded& discarded,
        key_type const& key,
        CanonicalizeClientPointerType<Policy> data,
        [[maybe_unused]] Policy policy,
        [[maybe_unused]] Callback&& replaceCallback)
{
    // Return canonical value, store if needed, refresh in cache
    // Return values: true=we had the data already

    // `Policy` is one of:
    //   - detail::ReplaceCached: always replace the cached value with `data`;
    //     `data` is never written back and may be const.
    //   - detail::ReplaceClient: keep the cached value and write it back into
    //     `data` (the client's pointer), which must therefore be writable.
    //   - detail::ReplaceDynamically: call `replaceCallback` to decide at run
    //     time; `data` must be writable.
    // For the latter two the write-back below requires a mutable `data`, so
    // passing a const argument is a compile error.
    //
    // Whichever pointer loses its place, the cached one or the client's, is
    // moved into `discarded` and not simply overwritten: it may be the last
    // one to its object, and the caller destroys it after unlocking.
    constexpr bool replaceCached = std::is_same_v<Policy, detail::ReplaceCached>;

    auto& map = partition->map;
    auto const cit = map.find(key);

    if (cit == map.end())
    {
        map.emplace(
            std::piecewise_construct,
            std::forward_as_tuple(key),
            std::forward_as_tuple(clock_.now(), data));
        ++partition->cacheCount;
        return false;
    }

    Entry& entry = cit->second;
    entry.touch(clock_.now());

    // `cached` is the object the cache has for the key.
    auto const shouldReplaceCached = [&]([[maybe_unused]] SharedPointerType const& cached) {
        if constexpr (replaceCached)
        {
            return true;
        }
        else if constexpr (std::is_same_v<Policy, detail::ReplaceClient>)
        {
            return false;
        }
        else
        {
            return replaceCallback(cached);
        }
    };

    if (entry.isCached())
    {
        if (shouldReplaceCached(entry.ptr.getStrong()))
        {
            discarded.emplace(std::move(entry.ptr));
            entry.ptr = data;
        }
        else if constexpr (!replaceCached)
        {
            discarded.emplace(std::move(data));
            data = entry.ptr.getStrong();
        }

        return true;
    }

    auto cachedData = entry.lock();

    if (cachedData)
    {
        if (shouldReplaceCached(cachedData))
        {
            // The entry holds the object weakly. Of the two pointers to it
            // here, the strong one is the one that can be the last.
            discarded.emplace(std::move(cachedData));
            entry.ptr = data;
        }
        else if constexpr (!replaceCached)
        {
            entry.ptr.convertToStrong();
            discarded.emplace(std::move(data));
            data = std::move(cachedData);
        }

        ++partition->cacheCount;
        return true;
    }

    discarded.emplace(std::move(entry.ptr));
    entry.ptr = data;
    ++partition->cacheCount;

    return false;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::canonicalize(
    key_type const& key,
    SharedPointerType& data,
    Callback&& replaceCallback)
{
    return canonicalizeImpl(
        key, data, detail::ReplaceDynamically{}, std::forward<Callback>(replaceCallback));
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeReplaceCache(key_type const& key, SharedPointerType const& data)
{
    return canonicalizeImpl(key, data, detail::ReplaceCached{});
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    canonicalizeReplaceClient(key_type const& key, SharedPointerType& data)
{
    return canonicalizeImpl(key, data, detail::ReplaceClient{});
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline SharedPointerType
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::fetch(
    key_type const& key)
{
    Discarded discarded;

    auto partition = lockFor(key);
    auto ret = initialFetch(partition, discarded, key);
    if (!ret)
        ++partition->misses;
    return ret;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class ReturnType>
inline auto
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::insert(
    key_type const& key,
    T const& value) -> ReturnType
{
    static_assert(
        std::is_same_v<std::shared_ptr<T>, SharedPointerType> ||
        std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>);

    if constexpr (std::is_same_v<std::shared_ptr<T>, SharedPointerType>)
    {
        auto p = std::make_shared<T>(std::cref(value));
        return canonicalizeReplaceClient(key, p);
    }
    if constexpr (std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>)
    {
        auto p = intr_ptr::makeShared<T>(std::cref(value));
        return canonicalizeReplaceClient(key, p);
    }
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline bool
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::retrieve(
    key_type const& key,
    T& data)
{
    // retrieve the value of the stored data
    auto const entry = fetch(key);

    if (!entry)
        return false;

    data = *entry;
    return true;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline auto
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::getKeys()
    const -> std::vector<key_type>
{
    std::vector<key_type> v;

    // The keys are copied one partition at a time, and room for them is made
    // while no lock is held. If a partition has more keys than there is room
    // for, the lock is dropped, the vector grown, and the partition tried
    // again; it may have grown itself meanwhile, so the attempts are bounded
    // and the last one allocates under the lock if it has to.
    constexpr int maxAttempts = 8;

    v.reserve(size());

    for (std::size_t p = 0; p != kPartitions; ++p)
    {
        for (int attempt = 1;; ++attempt)
        {
            std::size_t needed = 0;

            {
                auto const partition = lockPartition(p);
                needed = partition->map.size();

                if (v.capacity() - v.size() >= needed || attempt == maxAttempts)
                {
                    for (auto const& item : partition->map)
                        v.push_back(item.first);
                    break;
                }
            }

            JLOG(journal_.info()) << "getKeys(): Cache grew beyond allocated capacity. Have "
                                  << v.capacity() - v.size() << ", need " << needed
                                  << ". Retrying allocation";

            // What is needed, and a little extra in case the partition
            // grows again.
            v.reserve(v.size() + needed + (needed >> 3) + 1);
        }
    }

    return v;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline double
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::rate() const
{
    auto const counts = totals();
    auto const tot = counts.hits + counts.misses;
    if (tot == 0)
        return 0;
    return double(counts.hits) / tot;
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Handler>
inline SharedPointerType
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::fetch(
    key_type const& digest,
    Handler const& h)
{
    {
        Discarded discarded;

        auto partition = lockFor(digest);
        if (auto ret = initialFetch(partition, discarded, digest))
            return ret;
    }

    auto const sle = h();
    if (!sle)
        return {};

    auto partition = lockFor(digest);
    ++partition->misses;
    auto const [it, inserted] = partition->map.emplace(digest, Entry(clock_.now(), std::move(sle)));
    if (!inserted)
        it->second.touch(clock_.now());
    return it->second.ptr.getStrong();
}
// End CachedSLEs functions.

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
template <class Callback>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    fetchAndModify(key_type const& key, Callback&& callback)
{
    static_assert(
        std::is_same_v<std::shared_ptr<T>, SharedPointerType> ||
            std::is_same_v<intr_ptr::SharedPtr<T>, SharedPointerType>,
        "fetchAndModify requires std::shared_ptr<T> or intr_ptr::SharedPtr<T>");

    // Same pointer-type dispatch as insert(): the placeholder must have exactly
    // SharedPointerType so canonicalizeImpl can write the cached pointer back.
    SharedPointerType entry = [] {
        if constexpr (std::is_same_v<std::shared_ptr<T>, SharedPointerType>)
        {
            return std::make_shared<T>();
        }
        else
        {
            return intr_ptr::makeShared<T>();
        }
    }();

    // Takes the placeholder if the key already has an entry.
    Discarded discarded;

    auto partition = lockFor(key);
    canonicalizeImpl(partition, discarded, key, entry, detail::ReplaceClient{});

    ALWAYS(
        entry != nullptr, "xrpl::TaggedCache::fetchAndModify : entry present after canonicalize");

    callback(*entry);
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline SharedPointerType
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::initialFetch(
    LockedPartition& partition,
    Discarded& discarded,
    key_type const& key)
{
    auto& map = partition->map;
    auto const cit = map.find(key);
    if (cit == map.end())
        return {};

    Entry& entry = cit->second;
    if (entry.isCached())
    {
        ++partition->hits;
        entry.touch(clock_.now());
        return entry.ptr.getStrong();
    }

    if (auto strong = entry.lock())
    {
        // independent of cache size, so not counted as a hit
        entry.ptr = strong;
        ++partition->cacheCount;
        entry.touch(clock_.now());
        return strong;
    }

    // The entry has expired. Its pointer may be all that keeps the object's
    // memory from being released.
    discarded.emplace(std::move(entry.ptr));
    map.erase(cit);
    return {};
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::
    collectMetrics()
{
    auto const counts = totals();

    stats_.size.set(counts.cacheCount);

    beast::insight::Gauge::value_type hitRate(0);
    if (auto const total = counts.hits + counts.misses; total != 0)
        hitRate = (counts.hits * 100) / total;
    stats_.hitRate.set(hitRate);
}

template <
    class Key,
    class T,
    class SharedWeakUnionPointer,
    class SharedPointerType,
    class Hash,
    class KeyEqual,
    class Mutex>
inline void
TaggedCache<Key, T, SharedWeakUnionPointer, SharedPointerType, Hash, KeyEqual, Mutex>::sweepHelper(
    ClockType::time_point const& whenExpire,
    LockedPartition& partition,
    SweptPointersVector& stuffToSweep)
{
    auto& map = partition->map;

    int cacheRemovals = 0;
    int mapRemovals = 0;

    // Every entry contributes at most one pointer. Making room for all of
    // them now means that this function can only fail before it has removed
    // anything.
    stuffToSweep.reserve(map.size());

    auto cit = map.begin();
    while (cit != map.end())
    {
        if (cit->second.isWeak())
        {
            // weak
            if (cit->second.isExpired())
            {
                stuffToSweep.emplace_back(std::move(cit->second.ptr));
                ++mapRemovals;
                cit = map.erase(cit);
            }
            else
            {
                ++cit;
            }
        }
        else if (cit->second.lastAccess <= whenExpire)
        {
            // strong, expired
            ++cacheRemovals;
            if (cit->second.ptr.useCount() == 1)
            {
                stuffToSweep.emplace_back(std::move(cit->second.ptr));
                ++mapRemovals;
                cit = map.erase(cit);
            }
            else
            {
                // remains weakly cached. The copy keeps the object alive
                // while the entry turns weak, in case every other holder
                // lets go of it just now.
                stuffToSweep.push_back(cit->second.ptr);
                cit->second.ptr.convertToWeak();
                ++cit;
            }
        }
        else
        {
            // strong, not expired
            ++cit;
        }
    }

    partition->cacheCount -= cacheRemovals;

    if (mapRemovals || cacheRemovals)
    {
        JLOG(journal_.debug()) << "TaggedCache partition sweep " << name_
                               << ": cache = " << map.size() << "-" << cacheRemovals
                               << ", map-=" << mapRemovals;
    }
}

}  // namespace xrpl
