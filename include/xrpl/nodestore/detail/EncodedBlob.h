#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/safe_cast.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/nodestore/NodeObject.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace xrpl::node_store {

/**
 * Convert a NodeObject from in-memory to database format.
 *
 * The (suboptimal) database format consists of:
 *
 * - 8 prefix bytes which will typically be 0, but don't assume that's the
 *   case; earlier versions of the code would use these bytes to store the
 *   ledger index either once or twice.
 * - A single byte denoting the type of the object.
 * - The payload.
 *
 * @note This class is typically instantiated on the stack, so the size of
 *       the object does not matter as much as it normally would since the
 *       allocation is, effectively, free.
 *
 *       We leverage that fact to preallocate enough memory to handle most
 *       payloads as part of this object, eliminating the need for dynamic
 *       allocation. As of this writing ~98% of objects fit comfortably in
 *       600 bytes.
 *
 *       This class is not intended to be copied or moved. Turning it into
 *       a function is a better approach.
 */

class EncodedBlob
{
    /**
     * The 32-byte key of the serialized object.
     */
    UInt256 key_;

    /**
     * The size of the serialized data.
     */
    std::uint32_t size_;

    /**
     * A pre-allocated buffer for the serialized object.
     *
     * It is deliberately left uninitialized: every byte that is read is
     * written first.
     */
    std::array<std::uint8_t, 724> payload_;

    /**
     * A pointer to the serialized data.
     *
     * This may point to the pre-allocated buffer (if it is sufficiently
     * large) or to a dynamically allocated buffer.
     */
    std::uint8_t* const ptr_;

public:
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    explicit EncodedBlob(boost::intrusive_ptr<NodeObject> const& obj)
        : key_(obj->key())
        , size_(checkedCast<decltype(size_)>(obj->size() + 9))
        , ptr_((size_ <= payload_.size()) ? payload_.data() : new std::uint8_t[size_])
    {
        std::fill_n(ptr_, 8, std::uint8_t{0});
        ptr_[8] = static_cast<std::uint8_t>(obj->type());

        if (auto const data = obj->data(); !data.empty())
            std::copy_n(data.data(), data.size(), ptr_ + 9);
    }

    ~EncodedBlob()
    {
        XRPL_ASSERT(
            ((ptr_ == payload_.data()) && (size_ <= payload_.size())) ||
                ((ptr_ != payload_.data()) && (size_ > payload_.size())),
            "xrpl::node_store::EncodedBlob::~EncodedBlob : valid payload "
            "pointer");

        if (ptr_ != payload_.data())
            delete[] ptr_;
    }

    EncodedBlob(EncodedBlob const&) = delete;
    EncodedBlob&
    operator=(EncodedBlob const&) = delete;

    EncodedBlob(EncodedBlob&&) = delete;
    EncodedBlob&
    operator=(EncodedBlob&&) = delete;

    [[nodiscard]] UInt256 const&
    getKey() const noexcept
    {
        return key_;
    }

    [[nodiscard]] std::size_t
    getSize() const noexcept
    {
        return size_;
    }

    [[nodiscard]] void const*
    getData() const noexcept
    {
        return ptr_;
    }
};

}  // namespace xrpl::node_store
