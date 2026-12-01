#include <xrpld/overlay/Compression.h>

#include <xrpl/basics/Buffer.h>
#include <xrpl/basics/Lz4Block.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace xrpl::compression {

// Each of these switches over the algorithms without a default label, so that
// the compiler points at them when an algorithm is added. What follows the
// switch is reached for Algorithm::None, which is not an algorithm to compress
// with, and for a value that is not an enumerator at all.

std::optional<std::size_t>
compressBound(Algorithm algorithm, std::size_t size) noexcept
{
    switch (algorithm)
    {
        case Algorithm::LZ4:
            return lz4::compressBound(size);
        case Algorithm::None:
            break;
    }

    // LCOV_EXCL_START
    UNREACHABLE("xrpl::compression::compressBound : invalid compression algorithm");
    return std::nullopt;
    // LCOV_EXCL_STOP
}

bool
compress(
    Algorithm algorithm,
    std::span<std::uint8_t const> in,
    std::span<std::uint8_t>& out) noexcept
{
    switch (algorithm)
    {
        case Algorithm::LZ4:
            return lz4::compress(in, out);
        case Algorithm::None:
            break;
    }

    // LCOV_EXCL_START
    UNREACHABLE("xrpl::compression::compress : invalid compression algorithm");
    return false;
    // LCOV_EXCL_STOP
}

std::optional<Buffer>
decompress(
    Algorithm algorithm,
    std::span<std::uint8_t const> in,
    std::size_t size,
    std::size_t limit)
{
    // A message with nothing in it is never sent compressed.
    if (size == 0 || size > limit)
        return std::nullopt;

    switch (algorithm)
    {
        case Algorithm::LZ4:
            return lz4::decompress(in, size);
        case Algorithm::None:
            break;
    }

    // LCOV_EXCL_START
    UNREACHABLE("xrpl::compression::decompress : invalid compression algorithm");
    return std::nullopt;
    // LCOV_EXCL_STOP
}

}  // namespace xrpl::compression
