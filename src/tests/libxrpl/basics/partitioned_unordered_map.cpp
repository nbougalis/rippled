#include <xrpl/basics/partitioned_unordered_map.h>

#include <xrpl/basics/UnorderedContainers.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <set>
#include <string>
#include <type_traits>
#include <utility>

namespace xrpl {

namespace {

template <std::size_t N>
using Map = HardenedPartitionedHashMap<N, std::uint32_t, std::string>;

// Both iterators are standard forward iterators.
static_assert(std::forward_iterator<Map<16>::Iterator>);
static_assert(std::forward_iterator<Map<16>::ConstIterator>);

// Only the mutable one gives write access to the mapped value.
static_assert(std::is_same_v<
              std::iter_reference_t<Map<16>::Iterator>,
              std::pair<std::uint32_t const, std::string>&>);
static_assert(std::is_same_v<
              std::iter_reference_t<Map<16>::ConstIterator>,
              std::pair<std::uint32_t const, std::string> const&>);

// A mutable iterator converts to a const one, and not the other way round.
static_assert(std::is_convertible_v<Map<16>::Iterator, Map<16>::ConstIterator>);
static_assert(!std::is_convertible_v<Map<16>::ConstIterator, Map<16>::Iterator>);

// A const container hands out const iterators.
static_assert(
    std::is_same_v<decltype(std::declval<Map<16> const&>().begin()), Map<16>::ConstIterator>);
static_assert(
    std::is_same_v<decltype(std::declval<Map<16> const&>().find(0)), Map<16>::ConstIterator>);

}  // namespace

TEST(PartitionedUnorderedMapTest, partition_count_is_a_property_of_the_type)
{
    static_assert(Map<1>::partitions() == 1);
    static_assert(Map<16>::partitions() == 16);
    static_assert(Map<64>::partitions() == 64);

    EXPECT_EQ(Map<16>{}.size(), 0);
}

TEST(PartitionedUnorderedMapTest, a_key_selects_its_partition_by_mask)
{
    static constexpr std::uint32_t kKeys = 1000;

    Map<16> map;

    for (std::uint32_t k = 0; k < kKeys; ++k)
        EXPECT_TRUE(map.emplace(k, std::to_string(k)).second);
    EXPECT_EQ(map.size(), kKeys);

    // An integral key is its own extract(), so key k lands in partition
    // k % 16, and nowhere else.
    std::size_t total = 0;
    for (std::size_t p = 0; p < map.partitions(); ++p)
    {
        auto const& partition = map.partition(p);
        total += partition.size();
        for (auto const& [key, value] : partition)
        {
            EXPECT_EQ(key & 15u, p);
            EXPECT_EQ(value, std::to_string(key));
        }
    }
    EXPECT_EQ(total, kKeys);
}

TEST(PartitionedUnorderedMapTest, find_emplace_and_erase)
{
    Map<16> map;

    EXPECT_EQ(map.find(7), map.end());

    auto const [it, inserted] = map.emplace(7, "seven");
    EXPECT_TRUE(inserted);
    EXPECT_EQ(it->second, "seven");

    // A second emplace finds the existing entry.
    EXPECT_FALSE(map.emplace(7, "again").second);
    ASSERT_NE(map.find(7), map.end());
    EXPECT_EQ(map.find(7)->second, "seven");

    map[23] = "twenty-three";  // same partition as 7
    map[8] = "eight";
    EXPECT_EQ(map.size(), 3);

    map.erase(map.find(7));
    EXPECT_EQ(map.find(7), map.end());
    EXPECT_EQ(map.size(), 2);
    EXPECT_EQ(map.find(23)->second, "twenty-three");

    map.clear();
    EXPECT_EQ(map.size(), 0);
    EXPECT_EQ(map.begin(), map.end());
}

TEST(PartitionedUnorderedMapTest, iteration_visits_every_entry_once)
{
    static constexpr std::uint32_t kKeys = 500;

    Map<16> map;

    // Leave most partitions empty at first, so that iteration has to skip
    // them: only keys that select partitions 3 and 12.
    map.emplace(3, "a");
    map.emplace(12, "b");
    map.emplace(19, "c");

    std::set<std::uint32_t> seen;
    for (auto const& [key, value] : map)
        EXPECT_TRUE(seen.insert(key).second);
    EXPECT_EQ(seen, (std::set<std::uint32_t>{3, 12, 19}));

    for (std::uint32_t k = 0; k < kKeys; ++k)
        map.emplace(k, "x");

    seen.clear();
    for (auto const& [key, value] : map)
        EXPECT_TRUE(seen.insert(key).second);
    EXPECT_EQ(seen.size(), kKeys);

    // Erasing through the iterator walks the whole container.
    std::size_t erased = 0;
    for (auto it = map.begin(); it != map.end(); ++erased)
        it = map.erase(it);
    EXPECT_EQ(erased, kKeys);
    EXPECT_EQ(map.size(), 0);
}

TEST(PartitionedUnorderedMapTest, a_single_partition_holds_everything)
{
    Map<1> map;

    for (std::uint32_t k = 0; k < 100; ++k)
        map.emplace(k, "x");

    EXPECT_EQ(map.partition(0).size(), 100);
    EXPECT_EQ(map.size(), 100);
}

TEST(PartitionedUnorderedMapTest, const_and_mutable_iterators_interoperate)
{
    Map<16> map;
    map.emplace(3, "a");
    map.emplace(12, "b");
    map.emplace(19, "c");

    Map<16> const& constMap = map;

    // Lookups through the const container.
    ASSERT_NE(constMap.find(12), constMap.end());
    EXPECT_EQ(constMap.find(12)->second, "b");
    EXPECT_EQ(constMap.find(4), constMap.end());
    EXPECT_EQ(constMap.cbegin(), constMap.begin());

    // The two kinds compare with each other, and name the same positions.
    Map<16>::ConstIterator const converted = map.find(12);
    EXPECT_EQ(converted, constMap.find(12));
    EXPECT_EQ(map.find(12), constMap.find(12));
    EXPECT_EQ(map.end(), constMap.end());
    EXPECT_NE(map.begin(), constMap.end());

    // Write through a mutable iterator; the const view sees it.
    map.find(12)->second = "changed";
    EXPECT_EQ(constMap.find(12)->second, "changed");

    // Erase takes a const iterator and returns a mutable one.
    auto next = map.erase(constMap.find(3));
    EXPECT_EQ(map.size(), 2);
    ASSERT_NE(next, map.end());
    next->second = "after";
    EXPECT_EQ(map.find(next->first)->second, "after");

    // Post-increment returns the old position.
    auto it = constMap.begin();
    auto const first = it++;
    EXPECT_EQ(first, constMap.begin());
    EXPECT_NE(it, first);
    EXPECT_EQ(std::distance(constMap.begin(), constMap.end()), 2);
}

TEST(PartitionedUnorderedMapTest, an_empty_map_has_equal_begin_and_end)
{
    Map<16> map;
    Map<16> const& constMap = map;

    EXPECT_EQ(map.begin(), map.end());
    EXPECT_EQ(constMap.begin(), constMap.end());
    EXPECT_EQ(constMap.cbegin(), constMap.cend());

    // Still true once the only element, in the last partition, is gone.
    map.emplace(15, "last");
    EXPECT_NE(map.begin(), map.end());
    EXPECT_EQ(map.erase(map.begin()), map.end());
    EXPECT_EQ(map.begin(), map.end());
}

}  // namespace xrpl
