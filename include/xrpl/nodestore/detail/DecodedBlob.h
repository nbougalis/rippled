#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/safe_cast.h>
#include <xrpl/nodestore/NodeObject.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstddef>
#include <cstdint>
#include <span>

namespace xrpl::node_store {

/**
 * Convert a key and an associated blob into a NodeObject.
 *
 * This will extract the information required to construct a NodeObject. It
 * also does consistency checking and returns the result, so it is possible
 * to determine if the data is corrupted without throwing an exception. Not
 * all forms of corruption are detected so further analysis will be needed
 * to eliminate false negatives.
 *
 * The data format is:
 *
 * | Bytes   | Contents                    |
 * |--------:|-----------------------------|
 * | 0...7   | Unused                      |
 * | 8       | One of NodeObjectType       |
 * | 9...end | The body of the object data |
 *
 * @note This defines the database format of a NodeObject!
 *
 * @param key The key of the object.
 * @param data The blob, in database format.
 * @param size The size of the blob, in bytes.
 * @return The object, or nullptr if the blob could not be decoded.
 */
[[nodiscard]] inline boost::intrusive_ptr<NodeObject>
decodeNodeObject(UInt256 const& key, void const* data, std::size_t size)
{
    if (size <= 9)
        return {};

    auto const* p = static_cast<std::uint8_t const*>(data);
    auto const type = safeCast<NodeObjectType>(p[8]);

    switch (type)
    {
        case NodeObjectType::Unknown:
        case NodeObjectType::Ledger:
        case NodeObjectType::AccountNode:
        case NodeObjectType::TransactionNode:
            return NodeObject::createObject(type, std::span{p + 9, size - 9}, key);
        default:
            return {};
    }
}

}  // namespace xrpl::node_store
