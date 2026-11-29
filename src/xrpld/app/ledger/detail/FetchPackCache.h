#pragma once

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/UnorderedContainers.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/chrono.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace xrpl {

/**
 * Fetch-pack nodes received from peers, keyed by node hash, held until an
 * acquire consumes them or they age out.
 *
 * Contents are not verified against the key here; the consumer does that.
 * An entry is handed out at most once.
 *
 * @note Thread-safe. size(), full() and the empty-cache path of take() do not
 * lock.
 */
class FetchPackCache
{
public:
    /**
     * @param targetSize Entry count above which sweep() shortens the age limit.
     * @param targetAge Age at which an unconsumed entry is dropped by sweep().
     * @param maxEntries Entry count at which insert() starts rejecting.
     * @param maxBytes Total payload bytes insert() will not exceed.
     * @param clock Clock used to stamp and expire entries.
     */
    FetchPackCache(
        std::size_t targetSize,
        Stopwatch::duration targetAge,
        std::size_t maxEntries,
        std::size_t maxBytes,
        Stopwatch& clock)
        : targetSize_(targetSize)
        , targetAge_(targetAge)
        , maxEntries_(maxEntries)
        , maxBytes_(maxBytes)
        , clock_(clock)
    {
    }

    /**
     * Stores a node unless one was already held for this hash, in which case
     * the held one is kept and its age is reset.
     *
     * @return true if the node was stored; false otherwise.
     */
    bool
    insert(UInt256 const& hash, Blob&& data)
    {
        if (data.empty())
            return false;

        auto const size = data.size();
        auto const now = clock_.now();

        std::scoped_lock const lock(mutex_);

        // bytes <= maxBytes_ always holds, so the subtraction cannot wrap.
        auto const bytes = bytes_.load(std::memory_order_relaxed);

        if (map_.size() >= maxEntries_ || size > maxBytes_ - bytes)
            return false;

        auto const [it, inserted] = map_.try_emplace(hash, std::move(data), now);
        if (inserted)
        {
            count_.store(map_.size(), std::memory_order_relaxed);
            bytes_.store(bytes + size, std::memory_order_relaxed);
        }
        else
        {
            it->second.lastTouch = now;
        }
        return true;
    }

    /**
     * Removes and returns the node held for this hash, if any.
     */
    [[nodiscard]] std::optional<Blob>
    take(UInt256 const& hash)
    {
        // Callers probe for every node they are missing, and the cache is
        // empty unless a fetch pack is in flight.
        if (count_.load(std::memory_order_relaxed) == 0)
            return std::nullopt;

        std::scoped_lock const lock(mutex_);

        if (auto node = map_.extract(hash))
        {
            hits_.fetch_add(1, std::memory_order_relaxed);
            count_.store(map_.size(), std::memory_order_relaxed);
            bytes_.store(
                bytes_.load(std::memory_order_relaxed) - node.mapped().data.size(),
                std::memory_order_relaxed);

            return std::move(node.mapped().data);
        }

        return std::nullopt;
    }

    /**
     * Drops entries older than the age limit. The limit shrinks in proportion
     * to how far the cache is over its target size, down to one second.
     */
    void
    sweep()
    {
        auto const count = count_.load(std::memory_order_relaxed);

        if (count == 0)
            return;

        // Destroyed after the lock is released.
        std::vector<Map::node_type> expired;
        expired.reserve(count);

        auto const now = clock_.now();

        std::scoped_lock const lock(mutex_);

        auto const expiration = [this, now]() -> Stopwatch::time_point {
            auto const size = map_.size();
            if (targetSize_ == 0 || size <= targetSize_)
                return now - targetAge_;

            // Linear ramp: targetAge_ at the soft cap, the floor at the hard cap.
            auto const room = static_cast<std::int64_t>(maxEntries_ - size);
            auto const span = static_cast<std::int64_t>(maxEntries_ - targetSize_);
            return now -
                std::max<Stopwatch::duration>(targetAge_ * room / span, std::chrono::seconds{1});
        }();

        auto bytes = bytes_.load(std::memory_order_relaxed);

        for (auto it = map_.begin(); it != map_.end();)
        {
            if (it->second.lastTouch <= expiration)
            {
                bytes -= it->second.data.size();
                expired.push_back(map_.extract(it++));
            }
            else
            {
                ++it;
            }
        }

        count_.store(map_.size(), std::memory_order_relaxed);
        bytes_.store(bytes, std::memory_order_relaxed);
    }

    /**
     * @return Number of nodes held. May lag a concurrent insert or take.
     */
    [[nodiscard]] std::size_t
    size() const noexcept
    {
        return count_.load(std::memory_order_relaxed);
    }

    /**
     * @return Bytes of node data held. May lag a concurrent insert or take.
     */
    [[nodiscard]] std::size_t
    bytes() const noexcept
    {
        return bytes_.load(std::memory_order_relaxed);
    }

    /**
     * @return true if insert() would currently reject on the entry limit, or
     * the byte budget is used up. Advisory: it may lag a concurrent insert or
     * take, and a node larger than the remaining bytes is rejected even when
     * this returns false.
     */
    [[nodiscard]] bool
    full() const noexcept
    {
        return count_.load(std::memory_order_relaxed) >= maxEntries_ ||
            bytes_.load(std::memory_order_relaxed) >= maxBytes_;
    }

private:
    struct Entry
    {
        Blob data;
        Stopwatch::time_point lastTouch;
    };

    // Keys come from peers, so the hash must be seeded.
    using Map = HardenedHashMap<UInt256, Entry>;

    std::size_t const targetSize_;
    Stopwatch::duration const targetAge_;
    std::size_t const maxEntries_;
    std::size_t const maxBytes_;
    Stopwatch& clock_;

    std::mutex mutex_;
    Map map_;
    std::atomic<std::size_t> count_{0};
    std::atomic<std::size_t> bytes_{0};
    std::atomic<std::uint64_t> hits_{0};
};

}  // namespace xrpl
