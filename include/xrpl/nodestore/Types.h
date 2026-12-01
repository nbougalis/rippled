#pragma once

#include <xrpl/nodestore/NodeObject.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstddef>
#include <vector>

namespace xrpl::node_store {

// This value is used to pre-allocate storage inside batch objects
// and does not affect the amount written.
inline constexpr std::size_t kBatchWritePreallocationSize = 256;

// This sets a limit on the maximum number of writes in a batch, but
// actual usage can be twice this since we have a new batch growing
// as we write the old.
inline constexpr std::size_t kBatchWriteLimitSize = 65536;

/**
 * Return codes from Backend operations.
 */
enum class Status {
    Ok = 0,
    NotFound = 1,
    DataCorrupt = 2,
    Unknown = 3,
    BackendError = 4,

    CustomCode = 100,
};

/**
 * A batch of NodeObjects to write at once.
 */
using Batch = std::vector<boost::intrusive_ptr<NodeObject>>;

}  // namespace xrpl::node_store
