#pragma once

#include <xrpl/beast/hash/uhash.h>

#include <cstddef>
#include <string>

namespace xrpl {

/**
 * Reduce a key to an integer that a container can pick a partition with.
 *
 * A partitioned container, such as TaggedCache, selects the partition a key
 * belongs to from the low bits of this value. It is not the hash the
 * container looks the key up with, so it has to be cheap rather than hard to
 * predict, and it should spread the keys evenly.
 *
 * The primary template serves keys that convert to an integer. Other key
 * types provide a specialization.
 */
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

}  // namespace xrpl
