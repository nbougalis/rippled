#pragma once

#include <bit>
#include <charconv>
#include <concepts>
#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace xrpl::rpc {

/**
 * The parts of a CTID (Concise Transaction ID).
 *
 * A CTID identifies a transaction by where it is, rather than by its hash:
 * the ledger that holds it, its index within that ledger, and the network
 * the ledger belongs to.
 *
 * It is a 64-bit value: a 4-bit marker, then the ledger sequence in the
 * rest of the upper 32 bits, then the transaction index and the network ID
 * in 16 bits each.
 *
 * @see https://github.com/XRPLF/XRPL-Standards/discussions/34
 */
struct CTID
{
    std::uint32_t ledgerSeq;
    std::uint16_t txnIndex;
    std::uint16_t networkID;

    [[nodiscard]] friend constexpr bool
    operator==(CTID, CTID) noexcept = default;
};

namespace ctid {

/**
 * The bits of a CTID that hold the marker.
 */
inline constexpr std::uint64_t kMarkerMask{0xF000'0000'0000'0000};

/**
 * The value of those bits in every CTID.
 */
inline constexpr std::uint64_t kMarker{0xC000'0000'0000'0000};

/**
 * The largest ledger sequence that fits beside the marker.
 */
inline constexpr std::uint32_t kMaxLedgerSeq{~kMarkerMask >> 32};

static_assert((kMarker & kMarkerMask) == kMarker);
static_assert(std::has_single_bit(std::uint64_t{kMaxLedgerSeq} + 1));

/**
 * Encodes a CTID.
 *
 * @param ledgerSeq The ledger sequence; at most kMaxLedgerSeq.
 * @param txnIndex The index of the transaction in the ledger; at most 0xFFFF.
 * @param networkID The network ID; at most 0xFFFF.
 * @return The CTID as 16 uppercase hexadecimal digits, or std::nullopt if
 *          a value does not fit in the bits the format has for it.
 */
[[nodiscard]] inline std::optional<std::string>
encodeCTID(std::uint32_t ledgerSeq, std::uint32_t txnIndex, std::uint32_t networkID)
{
    if (ledgerSeq > kMaxLedgerSeq || !std::in_range<std::uint16_t>(txnIndex) ||
        !std::in_range<std::uint16_t>(networkID))
        return std::nullopt;

    auto const value = kMarker | (std::uint64_t{ledgerSeq} << 32) |
        (std::uint64_t{txnIndex} << 16) | std::uint64_t{networkID};

    // The marker occupies the top four bits and is never zero, so the value
    // always has 16 hex digits by construction and needs no padding.
    return std::format("{:X}", value);
}

/**
 * Encodes a CTID from its parts.
 *
 * @param ctid The ledger sequence, transaction index and network ID.
 * @return The CTID as 16 uppercase hexadecimal digits, or std::nullopt if
 *          the ledger sequence is larger than kMaxLedgerSeq.
 */
[[nodiscard]] inline std::optional<std::string>
encodeCTID(CTID ctid)
{
    return encodeCTID(ctid.ledgerSeq, ctid.txnIndex, ctid.networkID);
}

/**
 * Decodes a CTID given as a number.
 *
 * The type of the argument decides, at compile time, whether the call is
 * accepted:
 *
 *  - An integer is accepted, signed or unsigned.
 *  - bool and the character types are rejected. The language treats them as
 *    integers, but a value of one of those types is never a CTID.
 *  - The floating-point types are rejected.
 *
 * @param ctid The CTID.
 * @return The decoded CTID, or std::nullopt if the value is negative, too
 *         large for 64 bits, or does not carry the CTID marker.
 */
template <std::integral T>
    requires(
        !std::same_as<T, bool> && !std::same_as<T, char> && !std::same_as<T, wchar_t> &&
        !std::same_as<T, char8_t> && !std::same_as<T, char16_t> && !std::same_as<T, char32_t>)
[[nodiscard]] constexpr std::optional<CTID>
decodeCTID(T ctid) noexcept
{
    // A value that is outside the range of values representable as a 64-bit
    // unsigned integer is not a CTID.
    if (!std::in_range<std::uint64_t>(ctid))
        return std::nullopt;

    if (auto const value = static_cast<std::uint64_t>(ctid); (value & kMarkerMask) == kMarker)
    {
        return CTID{
            .ledgerSeq = static_cast<std::uint32_t>((value & ~kMarkerMask) >> 32),
            .txnIndex = static_cast<std::uint16_t>(value >> 16),
            .networkID = static_cast<std::uint16_t>(value),
        };
    }

    return std::nullopt;
}

/**
 * Decodes a CTID given as text.
 *
 * @param ctid The CTID: exactly 16 hexadecimal digits, in either case.
 * @return The decoded CTID, or std::nullopt if the text is not one.
 */
[[nodiscard]] inline std::optional<CTID>
decodeCTID(std::string_view ctid) noexcept
{
    if (ctid.size() != 16)
        return std::nullopt;

    std::uint64_t value = 0;

    auto const* const first = ctid.data();
    auto const* const last = first + ctid.size();
    auto const [ptr, ec] = std::from_chars(first, last, value, 16);

    // Reject text that is not made up of hexadecimal digits only.
    if (ec != std::errc{} || ptr != last)
        return std::nullopt;

    return decodeCTID(value);
}

}  // namespace ctid

// Import the public names into the xrpl::rpc namespace.
using ctid::decodeCTID;
using ctid::encodeCTID;

}  // namespace xrpl::rpc
