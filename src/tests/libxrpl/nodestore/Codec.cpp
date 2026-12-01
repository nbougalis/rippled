#include <xrpl/nodestore/detail/codec.h>

#include <xrpl/basics/ByteUtilities.h>
#include <xrpl/basics/Lz4Block.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/detail/Varint.h>
#include <xrpl/protocol/HashPrefix.h>

#include <gtest/gtest.h>
#include <nudb/detail/buffer.hpp>
#include <nudb/detail/stream.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace xrpl;
using namespace xrpl::node_store;

namespace {

// v1 inner-node layout: 16 hashes of 32 bytes each
constexpr std::size_t kHashCount = 16;
constexpr std::size_t kHashSize = 32;

std::vector<std::uint8_t>
makeInnerNode(std::size_t nonEmptySlots)
{
    using namespace nudb::detail;

    static constexpr std::size_t kInnerNodeSize = 525;

    std::array<std::uint8_t, kHashCount * kHashSize> hashes{};
    for (auto slot = 0uz; slot < nonEmptySlots; ++slot)
    {
        for (auto byte = 0uz; byte < kHashSize; ++byte)
        {
            std::size_t const offset = (slot * kHashSize) + byte;
            hashes[offset] = static_cast<std::uint8_t>((offset % 255) + 1);
        }
    }

    std::vector<std::uint8_t> blob(kInnerNodeSize);
    ostream os(blob.data(), blob.size());
    write<std::uint32_t>(os, 0);  // index
    write<std::uint32_t>(os, 0);  // unused
    write<std::uint8_t>(os, static_cast<std::uint8_t>(NodeObjectType::Unknown));
    write<std::uint32_t>(os, static_cast<std::uint32_t>(HashPrefix::InnerNode));
    write(os, hashes.data(), hashes.size());

    return blob;
}

std::uint8_t
codecType(std::pair<void const*, std::size_t> const& compressed)
{
    return static_cast<std::uint8_t const*>(compressed.first)[0];
}

}  // namespace

// All 16 hash slots populated - "full v1 inner node"
TEST(Codec, inner_node_full_roundtrip)
{
    static constexpr std::uint8_t kTypeInnerNodeFull = 3;

    auto const blob = makeInnerNode(kHashCount);

    nudb::detail::buffer compressBuf;
    auto const compressed = nodeobjectCompress(blob.data(), blob.size(), compressBuf);

    EXPECT_EQ(codecType(compressed), kTypeInnerNodeFull);
    EXPECT_EQ(compressed.second, sizeof(kTypeInnerNodeFull) + (kHashCount * kHashSize));

    nudb::detail::buffer decompressBuf;
    auto const restored = nodeobjectDecompress(compressed.first, compressed.second, decompressBuf);

    EXPECT_EQ(restored.second, blob.size());
    EXPECT_EQ(std::memcmp(restored.first, blob.data(), blob.size()), 0);
}

// Some hash slots empty - "compressed v1 inner node"
TEST(Codec, inner_node_compressed_roundtrip)
{
    static constexpr std::uint8_t kTypeInnerNodeCompressed = 2;
    static constexpr std::size_t kNonEmpty = 5;
    auto const blob = makeInnerNode(kNonEmpty);

    nudb::detail::buffer compressBuf;
    auto const compressed = nodeobjectCompress(blob.data(), blob.size(), compressBuf);

    EXPECT_EQ(codecType(compressed), kTypeInnerNodeCompressed);
    EXPECT_EQ(
        compressed.second,
        sizeof(kTypeInnerNodeCompressed) + sizeof(std::uint16_t) + (kNonEmpty * kHashSize));
    EXPECT_LT(compressed.second, blob.size());

    nudb::detail::buffer decompressBuf;
    auto const restored = nodeobjectDecompress(compressed.first, compressed.second, decompressBuf);

    EXPECT_EQ(restored.second, blob.size());
    EXPECT_EQ(std::memcmp(restored.first, blob.data(), blob.size()), 0);
}

// Anything that is not a v1 inner node - lz4 compressed
TEST(Codec, lz4_roundtrip)
{
    // A payload that is deliberately not a v1 inner node (any size other than 525), filled with a
    // short repeating pattern so lz4 actually shrinks it.
    static constexpr std::size_t kNonInnerNodeSize = 1000;
    static constexpr std::size_t kBytePatternPeriod = 7;
    static constexpr std::uint8_t kTypeLz4 = 1;

    std::vector<std::uint8_t> blob(kNonInnerNodeSize);
    for (auto i = 0uz; i < blob.size(); ++i)
        blob[i] = static_cast<std::uint8_t>(i % kBytePatternPeriod);

    nudb::detail::buffer compressBuf;
    auto const compressed = nodeobjectCompress(blob.data(), blob.size(), compressBuf);

    EXPECT_EQ(codecType(compressed), kTypeLz4);

    nudb::detail::buffer decompressBuf;
    auto const restored = nodeobjectDecompress(compressed.first, compressed.second, decompressBuf);

    EXPECT_EQ(restored.second, blob.size());
    EXPECT_EQ(std::memcmp(restored.first, blob.data(), blob.size()), 0);
}

// An uncompressed blob is never produced by the compressor but must still decode: leading varint 0
// followed by the raw payload.
TEST(Codec, uncompressed_passthrough)
{
    static constexpr std::uint8_t kTypeUncompressed = 0;
    static constexpr auto payload = std::to_array<std::uint8_t>({0xde, 0xad, 0xbe, 0xef, 0x2a});

    std::vector<std::uint8_t> blob;
    blob.push_back(kTypeUncompressed);  // leading varint type tag
    blob.insert(blob.end(), payload.begin(), payload.end());

    nudb::detail::buffer decompressBuf;
    auto const restored = nodeobjectDecompress(blob.data(), blob.size(), decompressBuf);

    EXPECT_EQ(restored.second, payload.size());
    EXPECT_EQ(std::memcmp(restored.first, payload.data(), payload.size()), 0);
}

TEST(Codec, rejects_empty_and_unknown_type)
{
    nudb::detail::buffer decompressBuf;

    EXPECT_THROW(nodeobjectDecompress(nullptr, 0, decompressBuf), std::runtime_error);

    // The largest value that a one-byte type can hold, and a byte that would be the start of a
    // longer varint: neither is a type in use.
    for (auto const type : std::to_array<std::uint8_t>({0x7F, 0x80}))
    {
        auto const blob = std::to_array<std::uint8_t>({type, 0x01, 0x02, 0x03});
        EXPECT_THROW(
            nodeobjectDecompress(blob.data(), blob.size(), decompressBuf), std::runtime_error)
            << "type " << static_cast<unsigned>(type);
    }
}

// The size in front of the lz4 data is a varint, and only its canonical encoding is accepted.
TEST(Codec, lz4_rejects_non_canonical_size)
{
    // A payload whose size is the smallest value that needs a two-byte varint
    static constexpr std::size_t kPayloadSize = 127;

    std::vector<std::uint8_t> const blob(kPayloadSize, 0x2a);

    nudb::detail::buffer compressBuf;
    auto const compressed = nodeobjectCompress(blob.data(), blob.size(), compressBuf);

    auto const* first = static_cast<std::uint8_t const*>(compressed.first);
    std::vector<std::uint8_t> record(first, first + compressed.second);

    // The type, then the size as 80 01, then the lz4 data
    ASSERT_GT(record.size(), 3u);
    ASSERT_EQ(record[1], 0x80);
    ASSERT_EQ(record[2], 0x01);

    nudb::detail::buffer decompressBuf;
    auto const restored = nodeobjectDecompress(record.data(), record.size(), decompressBuf);
    EXPECT_EQ(restored.second, blob.size());

    // The same size written as the single byte 7F: 127 is not a valid digit
    record.erase(record.begin() + 2);
    record[1] = 0x7F;

    EXPECT_THROW(
        nodeobjectDecompress(record.data(), record.size(), decompressBuf), std::runtime_error);
}

// A size that is too large for lz4 is rejected, even if its low 32 bits are the real size.
TEST(Codec, lz4_rejects_oversized_size)
{
    static constexpr std::size_t kPayloadSize = 127;
    static constexpr std::uint64_t kClaimedSize = (std::uint64_t{1} << 32) + kPayloadSize;

    std::vector<std::uint8_t> const blob(kPayloadSize, 0x2a);

    nudb::detail::buffer compressBuf;
    auto const compressed = nodeobjectCompress(blob.data(), blob.size(), compressBuf);

    auto const* first = static_cast<std::uint8_t const*>(compressed.first);
    std::vector<std::uint8_t> const record(first, first + compressed.second);

    // The type, the size in two bytes, then the lz4 data
    ASSERT_GT(record.size(), 3u);

    std::array<std::uint8_t, varint::kMaxBytes> buffer{};
    std::span<std::uint8_t> unused{buffer};
    ASSERT_TRUE(varint::write(unused, kClaimedSize));
    auto const size = std::span(buffer).first(buffer.size() - unused.size());

    // The same record, claiming the larger size
    std::vector<std::uint8_t> oversized{record[0]};
    oversized.insert(oversized.end(), size.begin(), size.end());
    oversized.insert(oversized.end(), record.begin() + 3, record.end());

    nudb::detail::buffer decompressBuf;
    EXPECT_THROW(
        nodeobjectDecompress(oversized.data(), oversized.size(), decompressBuf),
        std::runtime_error);
}

// A buffer is requested only for a size that the record could hold.
TEST(Codec, lz4_requests_no_buffer_for_an_invalid_size)
{
    static constexpr std::uint8_t kTypeLz4 = 1;
    static constexpr std::size_t kDataSize = 100;

    // Counts the buffers that it is asked for
    struct Factory
    {
        nudb::detail::buffer buffer;
        std::size_t requests = 0;

        void*
        operator()(std::size_t size)
        {
            ++requests;
            return buffer(size);
        }
    };

    // An lz4 record that states a size, followed by that much data. The data
    // is not valid, but the size is looked at first.
    auto const makeRecord = [](std::uint64_t size, std::size_t dataSize) {
        std::array<std::uint8_t, varint::kMaxBytes> buffer{};
        std::span<std::uint8_t> unused{buffer};
        EXPECT_TRUE(varint::write(unused, size));
        auto const written = std::span(buffer).first(buffer.size() - unused.size());

        std::vector<std::uint8_t> record{kTypeLz4};
        record.insert(record.end(), written.begin(), written.end());
        record.resize(record.size() + dataSize);
        return record;
    };

    // More than this much data could decompress to
    {
        Factory factory;
        auto const record = makeRecord((kDataSize * lz4::kMaxExpansion) + 1, kDataSize);
        EXPECT_THROW(
            nodeobjectDecompress(record.data(), record.size(), factory), std::runtime_error);
        EXPECT_EQ(factory.requests, 0u);
    }

    // More than is ever compressed, with enough data for it to be possible
    {
        Factory factory;
        auto const record = makeRecord(lz4::kMaxUncompressedSize + 1, megabytes(1));
        EXPECT_THROW(
            nodeobjectDecompress(record.data(), record.size(), factory), std::runtime_error);
        EXPECT_EQ(factory.requests, 0u);
    }

    // A size that is possible gets its buffer, and fails on the data
    {
        Factory factory;
        auto const record = makeRecord(kDataSize * lz4::kMaxExpansion, kDataSize);
        EXPECT_THROW(
            nodeobjectDecompress(record.data(), record.size(), factory), std::runtime_error);
        EXPECT_EQ(factory.requests, 1u);
    }
}
