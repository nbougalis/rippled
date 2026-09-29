#include <xrpl/protocol/Serializer.h>

#include <xrpl/basics/Blob.h>
#include <xrpl/basics/Slice.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STVector256.h>

#include <gtest/gtest.h>
#include <helpers/ThrowsRuntimeError.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace xrpl;
using xrpl::test::kVLDecodeTooLarge;
using xrpl::test::kVLEncodeTooLarge;
using xrpl::test::throwsRuntimeError;

TEST(Serializer, add32_roundtrip)
{
    static constexpr auto kValues = std::to_array<std::int32_t>({
        std::numeric_limits<std::int32_t>::min(),
        -1,
        0,
        1,
        std::numeric_limits<std::int32_t>::max(),
    });

    for (std::int32_t const value : kValues)
    {
        Serializer s;
        s.add32(value);
        EXPECT_EQ(s.size(), 4);
        SerialIter sit(s.slice());
        EXPECT_EQ(sit.geti32(), value);
    }
}

TEST(Serializer, add64_roundtrip)
{
    static constexpr auto kValues = std::to_array<std::int64_t>({
        std::numeric_limits<std::int64_t>::min(),
        -1,
        0,
        1,
        std::numeric_limits<std::int64_t>::max(),
    });

    for (std::int64_t const value : kValues)
    {
        Serializer s;
        s.add64(value);
        EXPECT_EQ(s.size(), 8);
        SerialIter sit(s.slice());
        EXPECT_EQ(sit.geti64(), value);
    }
}

namespace {

/**
 * Build the three bytes of a 3 byte header for a length. This is the inverse of
 * the decoder's arithmetic, so the tests check it against a length the encoder
 * accepts before they use it for one the encoder rejects.
 *
 * @param length The length the header states. It can be above the largest
 *     length the encoder writes.
 * @return The three header bytes.
 */
constexpr std::array<std::uint8_t, 3>
makeVLHeader3(std::size_t length)
{
    std::size_t const offset = length - detail::kVlMinLength3;
    return {
        static_cast<std::uint8_t>(detail::kVlMinLead3 + (offset >> 16)),
        static_cast<std::uint8_t>((offset >> 8) & 0xff),
        static_cast<std::uint8_t>(offset & 0xff),
    };
}

// The inverse must agree with the header that the encoder is known to write
// for the largest length: see kVLRoundTripCases below.
static_assert(makeVLHeader3(detail::kVlMaxLength) == std::array<std::uint8_t, 3>{254, 212, 23});

/**
 * Read a variable-length field, supplied as raw bytes, the way the
 * deserializer does.
 *
 * @param bytes The header, followed by as much of the payload as the test
 *     supplies.
 * @return The length of the field. Throws if the decoder rejects it.
 */
std::size_t
readVL(std::span<std::uint8_t const> bytes)
{
    SerialIter sit(Slice{bytes.data(), bytes.size()});
    return sit.getVL().size();
}

}  // namespace

// A 3 byte header can state lengths above the largest the encoder can write.
// Decoding must reject them rather than return a length that could never be
// serialized again. Only the header is supplied: the length is checked before
// the payload is read, so this message means that the length was refused, and
// "short buffer" would mean that it was accepted and the read ran off the end.
TEST(Serializer, get_vl_rejects_lengths_the_encoder_cannot_write)
{
    auto const firstBad = makeVLHeader3(detail::kVlMaxLength + 1);
    EXPECT_TRUE(throwsRuntimeError(
        [&firstBad] { static_cast<void>(readVL(firstBad)); }, kVLDecodeTooLarge));

    // Largest length the 3 byte arithmetic can express at all.
    auto const lastRepresentable = makeVLHeader3(detail::kVlMaxRepresentableLength);
    EXPECT_EQ(lastRepresentable, (std::array<std::uint8_t, 3>{254, 255, 255}));
    EXPECT_TRUE(throwsRuntimeError(
        [&lastRepresentable] { static_cast<void>(readVL(lastRepresentable)); }, kVLDecodeTooLarge));
}

// No header begins with the one lead byte past those that a 3 byte header
// uses, whatever follows it.
TEST(Serializer, get_vl_rejects_the_reserved_lead_byte)
{
    static constexpr std::array<std::uint8_t, 1> kAlone{255};
    EXPECT_TRUE(
        throwsRuntimeError([] { static_cast<void>(readVL(kAlone)); }, "reserved VL lead byte"));

    static constexpr std::array<std::uint8_t, 3> kFollowed{255, 0, 0};
    EXPECT_TRUE(
        throwsRuntimeError([] { static_cast<void>(readVL(kFollowed)); }, "reserved VL lead byte"));
}

// The lead byte fixes the width of the header, so a buffer that ends inside a
// header is refused, as is one that ends inside the payload which the header
// promises.
TEST(Serializer, get_vl_rejects_a_truncated_field)
{
    static constexpr std::string_view kShort = "short buffer";

    // Nothing at all.
    EXPECT_TRUE(throwsRuntimeError(
        [] { static_cast<void>(readVL(std::span<std::uint8_t const>{})); }, kShort));

    // The first lead byte of a 2 byte header, without its second byte.
    static constexpr std::array<std::uint8_t, 1> kHalfOf2{193};
    EXPECT_TRUE(throwsRuntimeError([] { static_cast<void>(readVL(kHalfOf2)); }, kShort));

    // The first lead byte of a 3 byte header, with one and then two of its
    // three bytes.
    static constexpr std::array<std::uint8_t, 1> kThirdOf3{241};
    EXPECT_TRUE(throwsRuntimeError([] { static_cast<void>(readVL(kThirdOf3)); }, kShort));

    static constexpr std::array<std::uint8_t, 2> kTwoThirdsOf3{241, 0};
    EXPECT_TRUE(throwsRuntimeError([] { static_cast<void>(readVL(kTwoThirdsOf3)); }, kShort));

    // A complete header for three bytes, followed by two.
    static constexpr std::array<std::uint8_t, 3> kShortPayload{3, 0xAB, 0xAB};
    EXPECT_TRUE(throwsRuntimeError([] { static_cast<void>(readVL(kShortPayload)); }, kShort));
}

// A field type reading its own length must be refused too, before it asks for
// any of the payload the length promises. STVector256 is the type of the
// sfAmendments field carried in a validation.
TEST(Serializer, field_decode_rejects_lengths_the_encoder_cannot_write)
{
    auto const firstBad = makeVLHeader3(detail::kVlMaxLength + 1);

    SerialIter sit(Slice{firstBad.data(), firstBad.size()});
    EXPECT_TRUE(throwsRuntimeError(
        [&sit] { STVector256 const oversized(sit, sfAmendments); }, kVLDecodeTooLarge));
}

namespace {

struct VLRoundTripCase
{
    std::string_view name;
    std::size_t length;
    // The header addVL must write, as literal bytes. Only the first
    // headerWidth bytes are used.
    std::array<std::uint8_t, 3> header;
    std::size_t headerWidth;
};

// The header bytes are literals, not values computed from the Serializer
// constants, so a change to a constant that changes the wire format fails here.
// These include the first and last length each header size covers, so they pin
// its boundaries.
constexpr auto kVLRoundTripCases = std::to_array<VLRoundTripCase>({
    {.name = "empty", .length = 0, .header = {0, 0, 0}, .headerWidth = 1},
    {.name = "one", .length = 1, .header = {1, 0, 0}, .headerWidth = 1},
    {.name = "max_1_byte", .length = 192, .header = {192, 0, 0}, .headerWidth = 1},
    {.name = "min_2_byte", .length = 193, .header = {193, 0, 0}, .headerWidth = 2},
    {.name = "max_2_byte", .length = 12'480, .header = {240, 255, 0}, .headerWidth = 2},
    {.name = "min_3_byte", .length = 12'481, .header = {241, 0, 0}, .headerWidth = 3},
    {.name = "mid_3_byte", .length = 20'000, .header = {241, 29, 95}, .headerWidth = 3},
    {.name = "max_3_byte", .length = 918'744, .header = {254, 212, 23}, .headerWidth = 3},
});

}  // namespace

struct AddVLRoundTripTest : ::testing::TestWithParam<VLRoundTripCase>
{
};

// Every header size round-trips through the public encode/decode pair, and the
// encoder writes exactly the expected header followed by the payload.
TEST_P(AddVLRoundTripTest, writes_the_header_and_reads_back_the_payload)
{
    auto const& testCase = GetParam();

    Blob payload(testCase.length);
    for (std::size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::uint8_t>(i);

    Serializer s;
    s.addVL(makeSlice(payload));

    ASSERT_EQ(s.size(), testCase.headerWidth + payload.size());
    auto const written = s.slice();
    EXPECT_EQ(
        Blob(written.begin(), written.begin() + testCase.headerWidth),
        Blob(testCase.header.begin(), testCase.header.begin() + testCase.headerWidth));

    SerialIter sit(s.slice());
    auto const read = sit.getVL();
    EXPECT_EQ(Blob(read.begin(), read.end()), payload);
    EXPECT_TRUE(sit.empty());
}

INSTANTIATE_TEST_SUITE_P(
    Serializer,
    AddVLRoundTripTest,
    ::testing::ValuesIn(kVLRoundTripCases),
    [](::testing::TestParamInfo<VLRoundTripCase> const& info) {
        return std::string{info.param.name};
    });

// A length the encoder cannot write must be refused at the point of writing,
// not silently truncated.
TEST(Serializer, add_vl_rejects_lengths_above_the_largest_header)
{
    {
        Blob const payload(detail::kVlMaxLength + 1, 0xAB);

        Serializer s;
        EXPECT_TRUE(
            throwsRuntimeError([&s, &payload] { s.addVL(makeSlice(payload)); }, kVLEncodeTooLarge));
        // Refused before anything was written, so no partial header is left.
        EXPECT_EQ(s.size(), 0);
    }

    {
        // STVector256::add writes all its entries as one field. Use one entry
        // more than fits in the largest length.
        std::size_t const numEntries = (detail::kVlMaxLength / UInt256::size()) + 1;
        STVector256 const entries{sfHashes, std::vector<UInt256>(numEntries, UInt256{1})};

        Serializer s;
        EXPECT_TRUE(throwsRuntimeError([&s, &entries] { entries.add(s); }, kVLEncodeTooLarge));
        EXPECT_EQ(s.size(), 0);
    }
}
