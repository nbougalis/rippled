#pragma once

#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

// VFALCO NOTE Intentionally not in the node_store namespace

namespace xrpl {

/**
 * The types of node objects.
 */
enum class NodeObjectType : std::uint16_t {
    Unknown = 0,
    Ledger = 1,
    AccountNode = 3,
    TransactionNode = 4,

    // Used for negative cache entries
    Dummy = 512,
};

/**
 * A simple object that the Ledger uses to store entries.
 *
 * NodeObjects are comprised of a type and a serialized data blob. They can
 * be uniquely identified by the SHA512-Half hash of the data blob.
 *
 * @note No checking is performed to make sure the hash matches the data.
 * @see SHAMap
 */
class NodeObject : public CountedObject<NodeObject>
{
public:
    static constexpr std::size_t kKeyBytes = 32;

private:
    // The data is stored immediately after the object itself, so the only
    // way to properly create one is to first allocate enough memory. This
    // constructor is private; use createObject instead.
    NodeObject(NodeObjectType type, std::span<std::uint8_t const> data, UInt256 const& hash);

public:
    /**
     * Create an object from fields.
     *
     * The payload is copied into the object.
     *
     * @param type The type of object.
     * @param data A buffer containing the payload.
     * @param hash The 256-bit hash of the payload data.
     */
    [[nodiscard]] static boost::intrusive_ptr<NodeObject>
    createObject(NodeObjectType type, std::span<std::uint8_t const> data, UInt256 const& hash);

    /**
     * Returns the type of this object.
     */
    [[nodiscard]] NodeObjectType
    type() const noexcept
    {
        return type_;
    }

    /**
     * Returns the hash of the data.
     */
    [[nodiscard]] UInt256 const&
    key() const noexcept
    {
        return hash_;
    }

    /**
     * Returns the size (in bytes) of the data associated with this object.
     */
    [[nodiscard]] std::size_t
    size() const noexcept
    {
        return size_;
    }

    /**
     * Returns the underlying data.
     */
    [[nodiscard]] std::span<std::uint8_t const>
    data() const noexcept
    {
        return {reinterpret_cast<std::uint8_t const*>(this) + sizeof(*this), size_};
    }

    /**
     * Support for boost::intrusive_ptr.
     */
    /** @{ */
    friend void
    intrusive_ptr_add_ref(NodeObject const* p) noexcept;

    friend void
    intrusive_ptr_release(NodeObject const* p) noexcept;
    /** @} */

    /**
     * Returns true if there is only a single reference to this node object.
     */
    [[nodiscard]] bool
    unique() const noexcept
    {
        return refcount_.load(std::memory_order_relaxed) == 1;
    }

private:
    /**
     * The reference count (for boost::intrusive_ptr) which is never zero!
     */
    mutable std::atomic<std::uint16_t> refcount_;

    /**
     * The type of the node object.
     */
    NodeObjectType const type_;

    /**
     * The size (in bytes) of the data associated with this object.
     */
    std::uint32_t size_;

    /**
     * The hash of this node object.
     */
    UInt256 const hash_;
};

}  // namespace xrpl
