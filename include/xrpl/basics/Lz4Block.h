#pragma once

/**
 * @file
 * LZ4 compression of blocks of bytes.
 *
 * These functions produce and consume raw LZ4 blocks. A block holds nothing
 * but the compressed data: neither its own size nor the size of the data it
 * decompresses to are part of it. Whoever stores or sends a block also has
 * to store or send those two sizes, in whatever way suits it.
 *
 * None of the functions throws on account of the data that it is given. Each
 * reports failure through its result, which the caller has to check.
 */

#include <xrpl/basics/Buffer.h>
#include <xrpl/basics/ByteUtilities.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace xrpl::lz4 {

/**
 * The most data that these functions compress, or decompress to.
 *
 * This is a limit of this interface and not of LZ4, which can take far more.
 * Nothing that is stored or sent comes close to it, and it bounds what a
 * damaged or hostile block can make whoever decompresses it allocate.
 */
inline constexpr std::size_t kMaxUncompressedSize = megabytes(128);

/**
 * The largest factor by which data can grow when it is decompressed.
 *
 * This is a property of the format: no block decompresses to more than this
 * many times its own size.
 */
inline constexpr std::uint8_t kMaxExpansion = 255;

/**
 * Returns the room that is always enough to compress an input of a given size.
 *
 * @param size The size of the input.
 * @return The size of the largest block that compress() can produce for an
 *         input of @p size bytes, or std::nullopt if that is more than
 *         @ref kMaxUncompressedSize and the input cannot be compressed.
 */
[[nodiscard]] std::optional<std::size_t>
compressBound(std::size_t size) noexcept;

/**
 * Returns the largest size that a block of a given size can decompress to.
 *
 * A block that claims to hold more than this is not valid, which can be told
 * before any memory is set aside for its data.
 *
 * @param size The size of the block.
 * @param factor How many times its own size the block may decompress to. The
 *               default is the limit of the format, which no valid block
 *               exceeds. A smaller factor is stricter, and rejects valid
 *               blocks whose data compressed better than that. It must be at
 *               least 2; the default is used in place of a smaller one.
 * @return @p size times @p factor, or the largest value of std::size_t if
 *         that is not representable.
 *
 * @note The result is relative to the block, and can be more than
 *       @ref kMaxUncompressedSize, which no data may exceed either.
 */
[[nodiscard]] std::size_t
decompressBound(std::size_t size, std::uint8_t factor = kMaxExpansion) noexcept;

/**
 * Compresses data, writing the block at the front of a buffer.
 *
 * @param in The data to compress.
 * @param out The buffer to write to. On success it is advanced past the
 *            block, so that it begins at the byte that follows it. On failure
 *            it is left unchanged, and what it holds is unspecified.
 * @return `true` if the block was written, or `false` if @p in is larger than
 *         @ref kMaxUncompressedSize or the block does not fit in @p out.
 *
 * @note A buffer with as much room as compressBound() returns is always large
 *       enough. A smaller one works too, if the data compresses well enough:
 *       a caller that only wants the block when it is smaller than some size
 *       can pass a buffer of that size, and treat failure as its answer.
 */
[[nodiscard]] bool
compress(std::span<std::uint8_t const> in, std::span<std::uint8_t>& out) noexcept;

/**
 * Decompresses a block into a buffer that it has to fill exactly.
 *
 * @param in The block. All of it is used: the block has no end marker, so
 *           the span has to cover it exactly.
 * @param out The buffer for the data, which has to be exactly as large as
 *            the data is. On failure what it holds is unspecified.
 * @return `true` if @p in is a valid block that decompresses to exactly as
 *         many bytes as @p out has room for, and `false` otherwise. That
 *         includes an @p out that is larger than @ref kMaxUncompressedSize.
 */
[[nodiscard]] bool
decompress(std::span<std::uint8_t const> in, std::span<std::uint8_t> out) noexcept;

/**
 * Decompresses a block into a buffer of its own.
 *
 * This is the function to use when the size of the data comes from the same
 * place as the block does, and so deserves the same trust: the buffer is not
 * allocated unless @p in could decompress to that much.
 *
 * @param in The block. All of it is used.
 * @param size The size of the data that the block is said to hold.
 * @param factor The largest factor by which the block may grow. See
 *               decompressBound().
 * @return The data, or std::nullopt if @p size is more than
 *         @ref kMaxUncompressedSize or than the block could decompress to,
 *         or if @p in is not a valid block that decompresses to exactly
 *         @p size bytes.
 *
 * @note A caller that has a smaller limit of its own has to apply it.
 */
[[nodiscard]] std::optional<Buffer>
decompress(std::span<std::uint8_t const> in, std::size_t size, std::uint8_t factor = kMaxExpansion);

}  // namespace xrpl::lz4
