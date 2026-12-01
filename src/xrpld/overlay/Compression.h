#pragma once

#include <xrpl/basics/Buffer.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace xrpl::compression {

constexpr std::size_t kHeaderBytes = 6;
constexpr std::size_t kHeaderBytesCompressed = 10;

// All values other than 'none' must have the high bit. The low order four bits
// must be 0.
enum class Algorithm : std::uint8_t { None = 0x00, LZ4 = 0x90 };

enum class Compressed : std::uint8_t { On, Off };

/**
 * Returns the room that is always enough to compress an input of a given size.
 *
 * @param algorithm The algorithm to compress with. It cannot be
 *                  Algorithm::None.
 * @param size The size of the input.
 * @return The size of the largest result that compress() can have for an
 *         input of @p size bytes, or std::nullopt if the algorithm cannot
 *         compress an input that large.
 */
[[nodiscard]] std::optional<std::size_t>
compressBound(Algorithm algorithm, std::size_t size) noexcept;

/**
 * Compresses data, writing the result at the front of a buffer.
 *
 * @param algorithm The algorithm to compress with. It cannot be
 *                  Algorithm::None.
 * @param in The data to compress.
 * @param out The buffer to write to. On success it is advanced past the
 *            compressed data, so that it begins at the byte that follows it.
 *            On failure it is left unchanged, and what it holds is
 *            unspecified.
 * @return `true` if the compressed data was written, or `false` if the
 *         algorithm cannot compress @p in or the result does not fit in
 *         @p out.
 */
[[nodiscard]] bool
compress(
    Algorithm algorithm,
    std::span<std::uint8_t const> in,
    std::span<std::uint8_t>& out) noexcept;

/**
 * Decompresses data into a buffer of its own.
 *
 * The size of the result is taken from the sender, so nothing is allocated
 * until it has been checked against @p limit and against what @p in could
 * decompress to.
 *
 * @param algorithm The algorithm that the data was compressed with. It cannot
 *                  be Algorithm::None.
 * @param in The compressed data. All of it is used.
 * @param size The size that the data is said to have once decompressed.
 * @param limit The largest size that the caller accepts.
 * @return The decompressed data, or std::nullopt if @p size is zero or more
 *         than @p limit, or if @p in is not valid compressed data that
 *         decompresses to exactly @p size bytes.
 */
[[nodiscard]] std::optional<Buffer>
decompress(
    Algorithm algorithm,
    std::span<std::uint8_t const> in,
    std::size_t size,
    std::size_t limit);

/**
 * Takes a number of bytes from a stream, as one contiguous block.
 *
 * Compressed data has to be contiguous to be decompressed, and a stream hands
 * out its data in chunks. If the bytes are all in one chunk they are used
 * where they are; they are copied only if they are spread over several.
 *
 * @tparam InputStream A google::protobuf::io::ZeroCopyInputStream.
 * @param in The stream to read from. On success it is left just past the
 *           bytes that were taken.
 * @param size The number of bytes to take.
 * @param scratch Holds the copy, if one has to be made.
 * @return The bytes, or std::nullopt if the stream ends before @p size bytes.
 *         They are valid for as long as both the data that @p in reads from
 *         and @p scratch are.
 */
template <class InputStream>
[[nodiscard]] std::optional<std::span<std::uint8_t const>>
contiguous(InputStream& in, std::size_t size, Buffer& scratch)
{
    void const* chunk = nullptr;
    int chunkSize = 0;

    std::uint8_t* copy = nullptr;
    std::size_t copied = 0;

    while (in.Next(&chunk, &chunkSize))
    {
        auto const available = static_cast<std::size_t>(chunkSize);
        auto const wanted = size - copied;
        auto const taken = std::min(available, wanted);

        // Whatever this chunk holds beyond what is wanted goes back
        auto const putBack = [&in, available, taken] {
            if (available != taken)
                in.BackUp(static_cast<int>(available - taken));
        };

        // Everything is in the first chunk that has anything
        if (copy == nullptr && taken == wanted)
        {
            putBack();
            return std::span{static_cast<std::uint8_t const*>(chunk), size};
        }

        if (taken == 0)
            continue;

        if (copy == nullptr)
            copy = scratch.alloc(size);

        std::copy_n(static_cast<std::uint8_t const*>(chunk), taken, copy + copied);
        copied += taken;

        if (copied == size)
        {
            putBack();
            return std::span<std::uint8_t const>{copy, size};
        }
    }

    return std::nullopt;
}

}  // namespace xrpl::compression
