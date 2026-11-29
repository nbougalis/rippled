#pragma once

#include <xrpl/beast/hash/uhash.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <array>
#include <bit>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace xrpl {

template <typename Key>
std::size_t
extract(Key const& key)
{
    return key;
}

template <>
inline std::size_t
extract(std::string const& key)
{
    return ::beast::Uhash<>{}(key);
}

/**
 * An unordered map split into a fixed number of independent partitions.
 *
 * A key always lands in the same partition, chosen from the low bits of
 * `extract(key)`. Each partition is a separate `std::unordered_map`, so a
 * caller that already holds whatever lock protects the container can hand
 * distinct partitions to distinct threads (see partition()).
 *
 * @tparam N The number of partitions. Must be a power of two, so that the
 *         partition is selected with a mask. It is a property of the type
 *         and does not depend on the machine the code runs on.
 */
template <
    std::size_t N,
    typename Key,
    typename Value,
    typename Hash,
    typename Pred = std::equal_to<Key>,
    typename Alloc = std::allocator<std::pair<Key const, Value>>>
    requires(std::has_single_bit(N))
class PartitionedUnorderedMap
{
public:
    using KeyType = Key;
    using MappedType = Value;
    using ValueType = std::pair<Key const, MappedType>;
    using SizeType = std::size_t;
    using DifferenceType = std::ptrdiff_t;
    using Hasher = Hash;
    using KeyEqual = Pred;
    using AllocatorType = Alloc;
    using Reference = ValueType&;
    using ConstReference = ValueType const&;
    using Pointer = ValueType*;
    using ConstPointer = ValueType const*;
    using MapType = std::unordered_map<KeyType, MappedType, Hasher, KeyEqual, AllocatorType>;
    using PartitionMapType = std::array<MapType, N>;

    /**
     * A forward iterator over every element of every partition.
     *
     * It is a position in two levels: a partition, and an element within
     * that partition. A valid iterator never rests at the end of a
     * partition; it moves on to the first element of the next partition
     * that has one. The end iterator is the position past the last
     * partition.
     *
     * @tparam IsConst Whether the iterator gives read-only access. A
     *         mutable iterator converts to a const one, not the reverse.
     */
    template <bool IsConst>
    class BasicIterator
    {
        // Picks the first type for a mutable iterator, the second for a const one.
        template <class Mutable, class Const>
        using Select = std::conditional_t<IsConst, Const, Mutable>;

        using Partitions = Select<PartitionMapType, PartitionMapType const>;
        using OuterIterator =
            Select<typename PartitionMapType::iterator, typename PartitionMapType::const_iterator>;
        using InnerIterator = Select<typename MapType::iterator, typename MapType::const_iterator>;

    public:
        // Required by std::iterator_traits.
        // NOLINTBEGIN(readability-identifier-naming)
        using iterator_category = std::forward_iterator_tag;
        using value_type = PartitionedUnorderedMap::ValueType;
        using difference_type = PartitionedUnorderedMap::DifferenceType;
        using reference =
            Select<PartitionedUnorderedMap::Reference, PartitionedUnorderedMap::ConstReference>;
        using pointer =
            Select<PartitionedUnorderedMap::Pointer, PartitionedUnorderedMap::ConstPointer>;
        // NOLINTEND(readability-identifier-naming)

        BasicIterator() = default;

        /**
         * Converts a mutable iterator to a const one.
         */
        template <bool OtherIsConst>
            requires(IsConst && !OtherIsConst)
        BasicIterator(BasicIterator<OtherIsConst> const& other)
            : map_(other.map_), ait_(other.ait_), mit_(other.mit_)
        {
        }

        reference
        operator*() const
        {
            return *mit_;
        }

        pointer
        operator->() const
        {
            return std::addressof(*mit_);
        }

        BasicIterator&
        operator++()
        {
            ++mit_;
            settle();
            return *this;
        }

        BasicIterator
        operator++(int)
        {
            BasicIterator tmp(*this);
            ++*this;
            return tmp;
        }

        friend bool
        operator==(BasicIterator const& lhs, BasicIterator const& rhs)
        {
            return lhs.map_ == rhs.map_ && lhs.ait_ == rhs.ait_ && lhs.mit_ == rhs.mit_;
        }

    private:
        friend class PartitionedUnorderedMap;

        template <bool>
        friend class BasicIterator;

        BasicIterator(Partitions* map, OuterIterator ait, InnerIterator mit)
            : map_(map), ait_(ait), mit_(mit)
        {
        }

        /**
         * If this rests at the end of a partition, move to the first element
         * of the next partition that has one.
         *
         * When there is none, the result is the end iterator: past the last
         * partition, with the element position left at the end of that last
         * partition, which is how end() is represented.
         */
        void
        settle()
        {
            while (mit_ == ait_->end())
            {
                if (++ait_ == map_->end())
                    return;
                mit_ = ait_->begin();
            }
        }

        Partitions* map_{nullptr};
        OuterIterator ait_{};
        InnerIterator mit_{};
    };

    using Iterator = BasicIterator<false>;
    using ConstIterator = BasicIterator<true>;

private:
    static std::size_t
    partitioner(Key const& key)
    {
        return extract(key) & (N - 1);
    }

    // The three helpers below serve both the const and the mutable overloads:
    // the constness of `Partitions` selects the iterator type.

    template <class Partitions>
    static BasicIterator<std::is_const_v<Partitions>>
    beginOf(Partitions& partitions)
    {
        BasicIterator<std::is_const_v<Partitions>> it(
            &partitions, partitions.begin(), partitions.front().begin());
        it.settle();
        return it;
    }

    template <class Partitions>
    static BasicIterator<std::is_const_v<Partitions>>
    endOf(Partitions& partitions)
    {
        return {&partitions, partitions.end(), partitions.back().end()};
    }

    template <class Partitions>
    static BasicIterator<std::is_const_v<Partitions>>
    findIn(Partitions& partitions, KeyType const& key)
    {
        auto const ait = partitions.begin() + partitioner(key);
        auto const mit = ait->find(key);
        if (mit == ait->end())
            return endOf(partitions);
        return {&partitions, ait, mit};
    }

public:
    PartitionedUnorderedMap() = default;

    /**
     * @return The number of partitions.
     */
    [[nodiscard]] static constexpr std::size_t
    partitions() noexcept
    {
        return N;
    }

    /**
     * Direct access to one partition.
     *
     * Distinct partitions share no state, so different threads may each
     * work on a different partition at the same time. Nothing here locks:
     * the caller is responsible for excluding every other use of the
     * container while that happens.
     *
     * @param index The partition, in the range [0, partitions()).
     * @return The map holding every key that selects this partition.
     */
    [[nodiscard]] MapType&
    partition(std::size_t index)
    {
        XRPL_ASSERT(index < N, "xrpl::PartitionedUnorderedMap::partition : valid index");
        return map_[index];
    }

    Iterator
    begin()
    {
        return beginOf(map_);
    }

    ConstIterator
    cbegin() const
    {
        return beginOf(map_);
    }

    ConstIterator
    begin() const
    {
        return cbegin();
    }

    Iterator
    end()
    {
        return endOf(map_);
    }

    ConstIterator
    cend() const
    {
        return endOf(map_);
    }

    ConstIterator
    end() const
    {
        return cend();
    }

    Iterator
    find(KeyType const& key)
    {
        return findIn(map_, key);
    }

    ConstIterator
    find(KeyType const& key) const
    {
        return findIn(map_, key);
    }

    template <class T, class U>
    std::pair<Iterator, bool>
    emplace(std::piecewise_construct_t const&, T&& keyTuple, U&& valueTuple)
    {
        auto const& key = std::get<0>(keyTuple);
        auto const ait = map_.begin() + partitioner(key);
        auto [mit, inserted] = ait->emplace(
            std::piecewise_construct, std::forward<T>(keyTuple), std::forward<U>(valueTuple));
        return {Iterator(&map_, ait, mit), inserted};
    }

    template <class T, class U>
    std::pair<Iterator, bool>
    emplace(T&& key, U&& val)
    {
        auto const ait = map_.begin() + partitioner(key);
        auto [mit, inserted] = ait->emplace(std::forward<T>(key), std::forward<U>(val));
        return {Iterator(&map_, ait, mit), inserted};
    }

    void
    clear()
    {
        for (auto& p : map_)
            p.clear();
    }

    Iterator
    erase(ConstIterator position)
    {
        // The const iterator only says where the element is. The container
        // is not const here, so the same position is reached through it.
        auto const ait = map_.begin() + (position.ait_ - map_.cbegin());

        Iterator it(&map_, ait, ait->erase(position.mit_));
        it.settle();
        return it;
    }

    std::size_t
    size() const
    {
        std::size_t ret = 0;
        for (auto const& p : map_)
            ret += p.size();
        return ret;
    }

    Value&
    operator[](Key const& key)
    {
        return map_[partitioner(key)][key];
    }

private:
    PartitionMapType map_{};
};

}  // namespace xrpl
