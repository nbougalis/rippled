#include <xrpl/basics/Lz4Block.h>

#include <xrpl/basics/Buffer.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <lz4.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>

namespace xrpl::lz4 {

// The limit of this interface cannot be more than LZ4 itself can take. It is
// also what keeps every size that is handed to LZ4 within range of an int.
static_assert(kMaxUncompressedSize <= LZ4_MAX_INPUT_SIZE);
static_assert(std::in_range<int>(kMaxUncompressedSize));

namespace {

// LZ4 takes its buffers as pointers to char, and their sizes as int.

char const*
chars(std::span<std::uint8_t const> bytes) noexcept
{
    return reinterpret_cast<char const*>(bytes.data());
}

char*
chars(std::span<std::uint8_t> bytes) noexcept
{
    return reinterpret_cast<char*>(bytes.data());
}

}  // namespace

std::optional<std::size_t>
compressBound(std::size_t size) noexcept
{
    if (size > kMaxUncompressedSize)
        return std::nullopt;

    return static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(size)));
}

std::size_t
decompressBound(std::size_t size, std::uint8_t factor) noexcept
{
    XRPL_ASSERT(factor >= 2, "xrpl::lz4::decompressBound : usable factor");

    // A factor that allows no growth at all would reject nearly every valid
    // block. The limit of the format rejects none, and is still a limit.
    if (factor < 2)
        factor = kMaxExpansion;

    if (size > std::numeric_limits<std::size_t>::max() / factor)
        return std::numeric_limits<std::size_t>::max();

    return size * factor;
}

bool
compress(std::span<std::uint8_t const> in, std::span<std::uint8_t>& out) noexcept
{
    if (in.size() > kMaxUncompressedSize)
        return false;

    // Room that does not fit in an int is more than any block can need.
    auto const room = std::min<std::size_t>(out.size(), std::numeric_limits<int>::max());

    auto const written = LZ4_compress_default(
        chars(in), chars(out), static_cast<int>(in.size()), static_cast<int>(room));

    if (written <= 0)
        return false;

    out = out.subspan(static_cast<std::size_t>(written));
    return true;
}

bool
decompress(std::span<std::uint8_t const> in, std::span<std::uint8_t> out) noexcept
{
    if (out.size() > kMaxUncompressedSize || !std::in_range<int>(in.size()))
        return false;

    auto const size = static_cast<int>(out.size());

    return LZ4_decompress_safe(chars(in), chars(out), static_cast<int>(in.size()), size) == size;
}

std::optional<Buffer>
decompress(std::span<std::uint8_t const> in, std::size_t size, std::uint8_t factor)
{
    // Nothing is allocated for more data than is ever compressed, or for more
    // than the block could hold.
    if (size > kMaxUncompressedSize || size > decompressBound(in.size(), factor))
        return std::nullopt;

    Buffer out(size);

    if (!decompress(in, std::span<std::uint8_t>{out.data(), out.size()}))
        return std::nullopt;

    return out;
}

}  // namespace xrpl::lz4
