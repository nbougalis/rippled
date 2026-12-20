#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/crypto/secure_erase.h>

#include <boost/endian/conversion.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

namespace xrpl {

/**
 * Message digest functions used in the codebase
 *
 * @note These are modeled to meet the requirements of `Hasher` in the
 *       `hash_append` interface, discussed in proposal:
 *
 *       N3980 "Types Don't Know #"
 *       http://www.open-std.org/jtc1/sc22/wg21/docs/papers/2014/n3980.html
 */

//------------------------------------------------------------------------------

namespace detail {

/**
 * Uninitialized storage for an object whose type is not visible here.
 *
 * This lets a class hold, by value, an object of a type that is only
 * defined in the implementation file (e.g. an OpenSSL context) without
 * exposing the header that defines it. The size and alignment are
 * supplied by the user, and are checked against the real type wherever
 * the storage is accessed through `as`.
 *
 * The storage is deliberately left uninitialized: whoever first calls
 * `as` is responsible for initializing the object.
 *
 * @tparam Size  The size of the stored object, in bytes.
 * @tparam Align The alignment of the storage.
 */
template <std::size_t Size, std::size_t Align = alignof(std::max_align_t)>
class OpaqueStorage
{
    alignas(Align) std::byte storage_[Size];

public:
    /**
     * Default constructor.
     *
     * @note This deliberately leaves the storage uninitialized. All
     *       users of this class need to call special initialization
     *       functions, so we avoid the dead store.
     */
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init, modernize-use-equals-default)
    OpaqueStorage() noexcept
    {
    }

    /**
     * Returns a pointer to the stored object.
     *
     * @tparam T The type of the stored object. It must be trivially
     *           copyable, be exactly `Size` bytes, and require an
     *           alignment no stricter than `Align`.
     * @return A pointer to the object stored in this storage.
     */
    template <class T>
    [[nodiscard]] T*
    as() noexcept
    {
        static_assert(
            std::is_trivially_copyable_v<T>, "the stored type must be trivially copyable");
        static_assert(sizeof(T) == Size, "the storage size does not match the stored type");
        static_assert(
            alignof(T) <= Align, "the storage is not sufficiently aligned for the stored type");

        // An object of type T begins its lifetime together with the array
        // (T is an implicit-lifetime type), but it has no value until it is
        // initialized through the returned pointer. std::launder is needed
        // to get a pointer to that object from a pointer to the storage.
        return std::launder(reinterpret_cast<T*>(storage_));
    }
};

}  // namespace detail

//------------------------------------------------------------------------------

/**
 * SHA-512 digest
 *
 * @note This uses the OpenSSL implementation
 */
class OpensslSha512Hasher
{
    detail::OpaqueStorage<216> ctx_;

public:
    static constexpr auto kEndian = boost::endian::order::native;

    using ResultType = std::array<std::uint8_t, 64>;

    OpensslSha512Hasher() noexcept;

    void
    operator()(void const* data, std::size_t size) noexcept;

    explicit
    operator ResultType() noexcept;
};

/**
 * SHA-256 digest
 *
 * @note This uses the OpenSSL implementation
 */
class OpensslSha256Hasher
{
    detail::OpaqueStorage<112> ctx_;

public:
    static constexpr auto kEndian = boost::endian::order::native;

    using ResultType = std::array<std::uint8_t, 32>;

    OpensslSha256Hasher() noexcept;

    void
    operator()(void const* data, std::size_t size) noexcept;

    explicit
    operator ResultType() noexcept;
};

//------------------------------------------------------------------------------

using Sha256Hasher = OpensslSha256Hasher;
using Sha512Hasher = OpensslSha512Hasher;

//------------------------------------------------------------------------------

/**
 * Returns the RIPEMD-160 digest of the SHA256 hash of the message.
 *
 * This operation is used to compute the 160-bit identifier
 * representing an XRPL account, from a message. Typically the
 * message is the public key of the account - which is not
 * stored in the account root.
 *
 * The same computation is used regardless of the cryptographic
 * scheme implied by the public key. For example, the public key
 * may be an ed25519 public key or a secp256k1 public key. Support
 * for new cryptographic systems may be added, using the same
 * formula for calculating the account identifier.
 *
 * Meets the requirements of Hasher (in hash_append)
 */
class RipeshaHasher
{
    Sha256Hasher h_;

public:
    static constexpr auto kEndian = boost::endian::order::native;

    using ResultType = std::array<std::uint8_t, 20>;

    void
    operator()(void const* data, std::size_t size) noexcept
    {
        h_(data, size);
    }

    explicit
    operator ResultType() noexcept;
};

//------------------------------------------------------------------------------

namespace detail {

/**
 * Returns the SHA512-Half digest of a message.
 *
 * The SHA512-Half is the first 256 bits of the
 * SHA-512 digest of the message.
 */
template <bool Secure>
class BasicSha512HalfHasher
{
    Sha512Hasher h_;

public:
    static constexpr auto kEndian = boost::endian::order::big;

    using ResultType = UInt256;

    ~BasicSha512HalfHasher()
    {
        if constexpr (Secure)
            secureErase(&h_, sizeof(h_));
    }

    void
    operator()(void const* data, std::size_t size) noexcept
    {
        h_(data, size);
    }

    explicit
    operator ResultType() noexcept
    {
        auto const digest = Sha512Hasher::ResultType(h_);
        return ResultType::fromVoid(digest.data());
    }
};

}  // namespace detail

using Sha512HalfHasher = detail::BasicSha512HalfHasher<false>;

// secure version
using Sha512HalfHasherS = detail::BasicSha512HalfHasher<true>;

//------------------------------------------------------------------------------

/**
 * Returns the SHA512-Half of a series of objects.
 */
template <class... Args>
Sha512HalfHasher::ResultType
sha512Half(Args const&... args)
{
    Sha512HalfHasher h;
    using beast::hash_append;
    hash_append(h, args...);
    return static_cast<Sha512HalfHasher::ResultType>(h);
}

/**
 * Returns the SHA512-Half of a series of objects.
 *
 * Postconditions:
 *     Temporary memory storing copies of
 *     input messages will be cleared.
 */
template <class... Args>
Sha512HalfHasherS::ResultType
sha512HalfS(Args const&... args)
{
    Sha512HalfHasherS h;
    using beast::hash_append;
    hash_append(h, args...);
    return static_cast<Sha512HalfHasherS::ResultType>(h);
}

}  // namespace xrpl
