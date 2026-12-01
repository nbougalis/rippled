#include <xrpl/basics/Lz4Block.h>

#include <xrpl/basics/Buffer.h>

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <vector>

using namespace xrpl;

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr auto kMaxSize = std::numeric_limits<std::size_t>::max();

// Data that compresses well: a short pattern, repeated.
Bytes
pattern(std::size_t size)
{
    static constexpr std::size_t kPeriod = 7;

    Bytes data(size);
    for (auto i = 0uz; i != size; ++i)
        data[i] = static_cast<std::uint8_t>(i % kPeriod);
    return data;
}

// Data that does not compress: the output of a random number generator.
Bytes
noise(std::size_t size)
{
    std::mt19937 generator(static_cast<std::mt19937::result_type>(size));

    Bytes data(size);
    for (auto& byte : data)
        byte = static_cast<std::uint8_t>(generator());
    return data;
}

// The block for some data, compressed into a buffer that is always big enough.
Bytes
compressed(Bytes const& data)
{
    auto const bound = lz4::compressBound(data.size());
    if (!bound)
    {
        ADD_FAILURE() << "no bound for " << data.size() << " bytes";
        return {};
    }

    Bytes block(*bound);
    std::span<std::uint8_t> out{block};
    if (!lz4::compress(data, out))
    {
        ADD_FAILURE() << "could not compress " << data.size() << " bytes";
        return {};
    }

    block.resize(block.size() - out.size());
    return block;
}

Bytes
bytes(Buffer const& buffer)
{
    return {buffer.data(), buffer.data() + buffer.size()};
}

}  // namespace

TEST(Lz4Block, compress_bound)
{
    // What LZ4 documents: the size, a byte for every 255 bytes, and 16 more
    EXPECT_EQ(lz4::compressBound(0), 16u);
    EXPECT_EQ(lz4::compressBound(254), 254u + 16u);
    EXPECT_EQ(lz4::compressBound(255), 255u + 1u + 16u);
    EXPECT_EQ(lz4::compressBound(1000), 1000u + 3u + 16u);

    EXPECT_TRUE(lz4::compressBound(lz4::kMaxUncompressedSize).has_value());
    EXPECT_EQ(lz4::compressBound(lz4::kMaxUncompressedSize + 1), std::nullopt);
    EXPECT_EQ(lz4::compressBound(kMaxSize), std::nullopt);
}

// Nothing larger than kMaxUncompressedSize is compressed or decompressed to.
TEST(Lz4Block, refuses_more_than_the_limit)
{
    static constexpr std::size_t kMegabyte = 1024uz * 1024uz;
    static constexpr auto kTooMuch = lz4::kMaxUncompressedSize + 1;

    EXPECT_EQ(lz4::kMaxUncompressedSize, 128 * kMegabyte);

    // This is never read or written: its size is all that is looked at
    auto const storage = std::make_unique_for_overwrite<std::uint8_t[]>(kTooMuch);
    std::span<std::uint8_t> const tooMuch{storage.get(), kTooMuch};

    // Too much to compress
    Bytes room(64);
    std::span<std::uint8_t> out{room};
    EXPECT_FALSE(lz4::compress(tooMuch, out));
    EXPECT_EQ(out.data(), room.data());
    EXPECT_EQ(out.size(), room.size());

    // Too much to decompress into
    auto const block = compressed(pattern(1000));
    EXPECT_FALSE(lz4::decompress(block, tooMuch));

    // And too much to allocate, even for a block that is large enough for its
    // data to be that long
    auto const large = tooMuch.first(kMegabyte);
    ASSERT_GE(lz4::decompressBound(large.size()), kTooMuch);
    EXPECT_FALSE(lz4::decompress(large, kTooMuch).has_value());
}

TEST(Lz4Block, decompress_bound)
{
    EXPECT_EQ(lz4::decompressBound(0), 0u);
    EXPECT_EQ(lz4::decompressBound(1), 255u);
    EXPECT_EQ(lz4::decompressBound(1000), 255000u);

    EXPECT_EQ(lz4::decompressBound(1000, 2), 2000u);
    EXPECT_EQ(lz4::decompressBound(1000, 16), 16000u);

    // The result does not wrap around
    EXPECT_EQ(lz4::decompressBound(kMaxSize / 255), (kMaxSize / 255) * 255);
    EXPECT_EQ(lz4::decompressBound((kMaxSize / 255) + 1), kMaxSize);
    EXPECT_EQ(lz4::decompressBound(kMaxSize), kMaxSize);
    EXPECT_EQ(lz4::decompressBound(kMaxSize, 2), kMaxSize);

#ifdef NDEBUG
    // A factor below 2 is asserted against. Where the assertion is compiled
    // out, the limit of the format takes its place.
    EXPECT_EQ(lz4::decompressBound(1000, 0), 255000u);
    EXPECT_EQ(lz4::decompressBound(1000, 1), 255000u);
#endif
}

TEST(Lz4Block, roundtrip)
{
    for (auto const size :
         {0uz, 1uz, 2uz, 15uz, 16uz, 17uz, 255uz, 256uz, 1000uz, 65535uz, 65536uz, 100000uz})
    {
        for (auto const& data : {pattern(size), noise(size)})
        {
            auto const block = compressed(data);
            ASSERT_FALSE(block.empty()) << "size " << size;

            Bytes restored(data.size());
            EXPECT_TRUE(lz4::decompress(block, restored)) << "size " << size;
            EXPECT_EQ(restored, data) << "size " << size;
        }
    }
}

TEST(Lz4Block, compress_advances_past_the_block)
{
    static constexpr std::size_t kExtra = 8;

    auto const data = pattern(1000);
    auto const block = compressed(data);

    Bytes buffer(lz4::compressBound(data.size()).value_or(0) + kExtra);
    std::span<std::uint8_t> out{buffer};
    ASSERT_TRUE(lz4::compress(data, out));

    // What is left begins right after the block
    EXPECT_EQ(out.data(), buffer.data() + block.size());
    EXPECT_EQ(out.size(), buffer.size() - block.size());
    EXPECT_EQ(
        Bytes(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(block.size())), block);
}

TEST(Lz4Block, compress_needs_enough_room)
{
    static constexpr std::size_t kRoom = 100;

    // Data that does not compress cannot fit in less room than it takes up
    auto const incompressible = noise(1000);
    Bytes buffer(kRoom);
    std::span<std::uint8_t> out{buffer};

    EXPECT_FALSE(lz4::compress(incompressible, out));
    EXPECT_EQ(out.data(), buffer.data());
    EXPECT_EQ(out.size(), buffer.size());

    // Data that compresses well does, without the room that the bound asks for
    auto const compressible = pattern(1000);
    ASSERT_GT(lz4::compressBound(compressible.size()).value_or(0), kRoom);

    EXPECT_TRUE(lz4::compress(compressible, out));
    EXPECT_LT(out.size(), buffer.size());

    // No room at all
    std::span<std::uint8_t> none;
    EXPECT_FALSE(lz4::compress(compressible, none));
    EXPECT_TRUE(none.empty());
}

TEST(Lz4Block, empty_input)
{
    // Nothing compresses to a block of one byte, which decompresses to nothing
    auto const block = compressed({});
    EXPECT_EQ(block, Bytes{0x00});

    std::span<std::uint8_t> const nothing;
    EXPECT_TRUE(lz4::decompress(block, nothing));

    // An empty span is not a block
    EXPECT_FALSE(lz4::decompress({}, nothing));
}

TEST(Lz4Block, decompress_needs_the_exact_size)
{
    auto const data = pattern(1000);
    auto const block = compressed(data);

    Bytes exact(data.size());
    EXPECT_TRUE(lz4::decompress(block, exact));

    Bytes tooSmall(data.size() - 1);
    EXPECT_FALSE(lz4::decompress(block, tooSmall));

    Bytes tooLarge(data.size() + 1);
    EXPECT_FALSE(lz4::decompress(block, tooLarge));

    EXPECT_FALSE(lz4::decompress(block, std::span<std::uint8_t>{}));
}

TEST(Lz4Block, decompress_rejects_damaged_blocks)
{
    auto const data = noise(1000);
    auto const block = compressed(data);
    Bytes restored(data.size());

    // Cut short
    for (auto const drop : {1uz, 2uz, 100uz, block.size() - 1})
    {
        EXPECT_FALSE(lz4::decompress(std::span(block).first(block.size() - drop), restored))
            << "without the last " << drop;
    }

    // With something after it
    auto longer = block;
    longer.push_back(0x00);
    EXPECT_FALSE(lz4::decompress(longer, restored));

    // Not a block at all: a run of literals that is longer than the input
    EXPECT_FALSE(lz4::decompress(Bytes(64, 0xFF), restored));
}

TEST(Lz4Block, decompress_into_its_own_buffer)
{
    for (auto const& data : {pattern(1000), noise(1000), pattern(100000)})
    {
        auto const block = compressed(data);

        auto const restored = lz4::decompress(block, data.size());
        ASSERT_TRUE(restored.has_value());
        EXPECT_EQ(bytes(*restored), data);

        // The size has to be the right one
        EXPECT_FALSE(lz4::decompress(block, data.size() - 1).has_value());
        EXPECT_FALSE(lz4::decompress(block, data.size() + 1).has_value());
    }
}

TEST(Lz4Block, decompress_does_not_allocate_for_an_impossible_size)
{
    auto const data = pattern(1000);
    auto const block = compressed(data);

    // The most that this block could hold, and one byte more
    auto const most = lz4::decompressBound(block.size());
    EXPECT_FALSE(lz4::decompress(block, most).has_value());
    EXPECT_FALSE(lz4::decompress(block, most + 1).has_value());

    // An attempt to allocate either of these would not go unnoticed
    EXPECT_FALSE(lz4::decompress(block, std::size_t{1} << 40).has_value());
    EXPECT_FALSE(lz4::decompress(block, kMaxSize).has_value());
}

TEST(Lz4Block, decompress_honors_the_factor)
{
    // A block that holds far more than twice its own size
    auto const data = pattern(10000);
    auto const block = compressed(data);
    ASSERT_GT(data.size(), block.size() * 100);

    EXPECT_TRUE(lz4::decompress(block, data.size()).has_value());
    EXPECT_TRUE(lz4::decompress(block, data.size(), 255).has_value());
    EXPECT_FALSE(lz4::decompress(block, data.size(), 100).has_value());
    EXPECT_FALSE(lz4::decompress(block, data.size(), 2).has_value());

    // One that holds less than it takes up is accepted with any factor
    auto const incompressible = noise(1000);
    EXPECT_TRUE(lz4::decompress(compressed(incompressible), incompressible.size(), 2).has_value());
}

// What kMaxExpansion states: not even a run of a single byte, which is the
// data that compresses best, grows by more than that.
TEST(Lz4Block, nothing_grows_by_more_than_the_factor)
{
    Bytes const data(1'000'000, 0x00);
    auto const block = compressed(data);

    EXPECT_GE(lz4::decompressBound(block.size()), data.size());
    EXPECT_GT(data.size(), block.size() * 250);

    auto const restored = lz4::decompress(block, data.size());
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(bytes(*restored), data);
}
