#pragma once

/**
 * @file
 * Variable-length integers ("varints") as stored in node store records.
 *
 * A varint holds an unsigned 64-bit value in 1 to 10 bytes. Smaller values take
 * fewer bytes.
 *
 * ## Format
 *
 * The value is written as its base-127 digits, least significant digit first,
 * one digit per byte:
 *
 *      bit    7   6   5   4   3   2   1   0
 *           +---+---------------------------+
 *           | C |           digit           |
 *           +---+---------------------------+
 *
 * - `digit` (bits 0 to 6) is a base-127 digit, in the range 0 to 126. The bit
 *   pattern 127 is not a digit and never appears.
 * - `C` (bit 7) is set on every byte except the last one.
 *
 * The value is the sum of `digit[i] * 127^i`, where `i` is the index of the byte.
 *
 * The encoding is canonical: every value has exactly one encoding, which is the
 * shortest one. The last byte of a multi-byte varint is therefore never zero.
 *
 *      bytes   largest value
 *      1       126
 *      2       16,128
 *      3       2,048,382
 *      4       260,144,640
 *      5       33,038,369,406
 *      10      2^64 - 1
 *
 * Examples:
 *
 *      value   bytes (hex)
 *      0       00
 *      1       01
 *      126     7E
 *      127     80 01
 *      128     81 01
 *      300     AE 02
 *      16128   FE 7E
 *      16129   80 80 01
 *
 * ## Compatibility
 *
 * This is not the base-128 varint used by Protocol Buffers (LEB128), which it
 * resembles: the digits here are base 127. The two encodings produce the same
 * bytes only for values below 127.
 *
 * The format is frozen. Node store databases already on disk contain values in
 * this encoding (see codec.h), so changing it would make them unreadable.
 *
 * ## Interface
 *
 * varint::read() and varint::write() work at the front of a span and advance
 * it past the varint, so that a record can be parsed or built front to back
 * without any offset arithmetic at the call site.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace xrpl::node_store::varint {

namespace detail {

// The radix: every byte carries one base-127 digit.
inline constexpr std::uint64_t kBase = 127;

// The bits of a byte that hold the digit.
inline constexpr std::uint8_t kDigitMask = 0x7F;

// Set on every byte of a varint except the last one.
inline constexpr std::uint8_t kContinuationBit = 0x80;

// Returns the number of bytes that the encoding of a value occupies.
[[nodiscard]] constexpr std::size_t
encodedSize(std::uint64_t value) noexcept
{
    std::size_t size = 1;
    while (value >= kBase)
    {
        value /= kBase;
        ++size;
    }
    return size;
}

}  // namespace detail

/**
 * The size of the longest varint, which is 10 bytes.
 *
 * A buffer with this much room can take the encoding of any value.
 */
inline constexpr std::size_t kMaxBytes =
    detail::encodedSize(std::numeric_limits<std::uint64_t>::max());

/**
 * Reads a varint from the front of a buffer.
 *
 * Only the canonical encoding is accepted, which is exactly what write()
 * produces. The input is rejected if:
 *
 * - the buffer ends before the last byte of the encoding;
 * - the encoding is longer than @ref kMaxBytes;
 * - the digit bits of any byte hold 127;
 * - the last byte of a multi-byte encoding is zero, which means that a shorter
 *   encoding of the same value exists;
 * - the value does not fit in 64 bits.
 *
 * @param in The buffer to read from. On success it is advanced past the
 *           varint, so that it begins at the byte that follows it. On failure
 *           it is left unchanged.
 * @return The value, or std::nullopt if @p in does not begin with a valid
 *         varint.
 */
[[nodiscard]] constexpr std::optional<std::uint64_t>
read(std::span<std::uint8_t const>& in) noexcept
{
    // The encoding ends at the first byte without the continuation bit. No
    // 64-bit value needs more than kMaxBytes, so there is no reason to look
    // further than that.
    std::size_t const limit = std::min(in.size(), kMaxBytes);

    std::size_t last = 0;
    while (last != limit && (in[last] & detail::kContinuationBit) != 0)
        ++last;

    if (last == limit)
        return std::nullopt;

    std::size_t const size = last + 1;

    // A zero in the most significant digit means a shorter encoding exists.
    if (size > 1 && in[last] == 0)
        return std::nullopt;

    // Accumulate from the most significant digit, which is in the last byte.
    std::uint64_t value = 0;
    for (std::size_t i = size; i != 0; --i)
    {
        std::uint64_t const digit = in[i - 1] & detail::kDigitMask;
        if (digit >= detail::kBase)
            return std::nullopt;

        // Checks that (value * base) + digit fits, without overflowing.
        if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / detail::kBase)
            return std::nullopt;

        value = (value * detail::kBase) + digit;
    }

    in = in.subspan(size);
    return value;
}

/**
 * Writes the encoding of a value at the front of a buffer.
 *
 * @param out The buffer to write to. On success it is advanced past the
 *            varint, so that it begins at the byte that follows it. On failure
 *            it is left unchanged and nothing is written.
 * @param value The value to encode.
 * @return `true` if the varint was written, or `false` if @p out is too small
 *         to hold it.
 *
 * @note A buffer with @ref kMaxBytes bytes of room is always large enough.
 */
[[nodiscard]] constexpr bool
write(std::span<std::uint8_t>& out, std::uint64_t value) noexcept
{
    std::size_t const size = detail::encodedSize(value);
    if (out.size() < size)
        return false;

    // Every byte except the last carries the continuation bit.
    for (std::size_t i = 0; i != size - 1; ++i)
    {
        out[i] = static_cast<std::uint8_t>((value % detail::kBase) | detail::kContinuationBit);
        value /= detail::kBase;
    }
    out[size - 1] = static_cast<std::uint8_t>(value);

    out = out.subspan(size);
    return true;
}

}  // namespace xrpl::node_store::varint
