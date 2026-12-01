#include <xrpl/nodestore/detail/Varint.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using namespace xrpl::node_store;

namespace {

using Bytes = std::vector<std::uint8_t>;

// The format is frozen, so its parameters are spelled out here instead of being
// taken from the header: a test that imports them cannot notice a wrong one.
constexpr std::uint64_t kBase = 127;
constexpr std::uint8_t kDigitMask = 0x7F;

constexpr auto kMaxValue = std::numeric_limits<std::uint64_t>::max();

// Powers of the radix that fit in 64 bits: 127^1 through 127^9.
constexpr unsigned kMaxExponent = 9;

constexpr std::uint64_t
pow127(unsigned exponent)
{
    std::uint64_t result = 1;
    for (unsigned i = 0; i != exponent; ++i)
        result *= kBase;
    return result;
}

// What reading a varint yields: the value and the number of bytes consumed.
struct Decoded
{
    std::uint64_t value = 0;
    std::size_t size = 0;

    [[nodiscard]] friend bool
    operator==(Decoded const&, Decoded const&) = default;
};

Bytes
encode(std::uint64_t value)
{
    std::array<std::uint8_t, varint::kMaxBytes> buffer{};
    std::span<std::uint8_t> out{buffer};
    if (!varint::write(out, value))
        ADD_FAILURE() << "varint::write failed for " << value;
    return {buffer.begin(), buffer.end() - static_cast<std::ptrdiff_t>(out.size())};
}

std::optional<Decoded>
decode(std::span<std::uint8_t const> input)
{
    auto in = input;
    auto const value = varint::read(in);

    if (!value)
    {
        // A failed read must leave the span exactly as it was
        EXPECT_EQ(in.data(), input.data());
        EXPECT_EQ(in.size(), input.size());
        return std::nullopt;
    }

    // A successful one consumes from the front and nothing else
    EXPECT_EQ(in.data() + in.size(), input.data() + input.size());
    return Decoded{.value = *value, .size = input.size() - in.size()};
}

// The interface is usable in constant expressions.
static_assert(varint::kMaxBytes == 10);

constexpr bool
readsAtCompileTime()
{
    std::array<std::uint8_t, 3> const bytes{0x80, 0x01, 0xFF};
    std::span<std::uint8_t const> in{bytes};
    return varint::read(in) == 127 && in.size() == 1 && in.front() == 0xFF;
}
static_assert(readsAtCompileTime());

constexpr bool
writesAtCompileTime()
{
    std::array<std::uint8_t, 3> bytes{};
    std::span<std::uint8_t> out{bytes};
    return varint::write(out, 127) && out.size() == 1 && bytes[0] == 0x80 && bytes[1] == 0x01;
}
static_assert(writesAtCompileTime());

}  // namespace

// The byte sequences documented in Varint.h
TEST(Varint, known_encodings)
{
    std::pair<std::uint64_t, Bytes> const cases[] = {
        {0, {0x00}},
        {1, {0x01}},
        {126, {0x7E}},
        {127, {0x80, 0x01}},
        {128, {0x81, 0x01}},
        {300, {0xAE, 0x02}},
        {16128, {0xFE, 0x7E}},
        {16129, {0x80, 0x80, 0x01}},
    };

    for (auto const& [value, bytes] : cases)
    {
        EXPECT_EQ(encode(value), bytes) << "value " << value;
        EXPECT_EQ(decode(bytes), (Decoded{.value = value, .size = bytes.size()}))
            << "value " << value;
    }
}

TEST(Varint, roundtrip)
{
    std::vector<std::uint64_t> values = {
        0,
        1,
        2,
        126,
        127,
        128,
        253,
        254,
        255,
        16127,
        16128,
        16129,
        0xffff,
        0xffffffff,
        0xffffffffffffUL,
        kMaxValue - 1,
        kMaxValue,
    };

    // The values around every point where the encoding grows by a byte
    for (unsigned exponent = 1; exponent <= kMaxExponent; ++exponent)
    {
        values.push_back(pow127(exponent) - 1);
        values.push_back(pow127(exponent));
        values.push_back(pow127(exponent) + 1);
    }

    for (auto const value : values)
    {
        auto const bytes = encode(value);
        EXPECT_EQ(decode(bytes), (Decoded{.value = value, .size = bytes.size()}))
            << "value " << value;
    }
}

TEST(Varint, size_boundaries)
{
    EXPECT_EQ(encode(0).size(), 1u);
    EXPECT_EQ(encode(kMaxValue).size(), varint::kMaxBytes);

    for (unsigned exponent = 1; exponent <= kMaxExponent; ++exponent)
    {
        EXPECT_EQ(encode(pow127(exponent) - 1).size(), exponent);
        EXPECT_EQ(encode(pow127(exponent)).size(), exponent + 1);
    }
}

TEST(Varint, write_advances_past_the_varint)
{
    static constexpr std::uint8_t kFill = 0xAA;

    for (auto const value : {std::uint64_t{0}, std::uint64_t{127}, std::uint64_t{16129}, kMaxValue})
    {
        auto const expected = encode(value);
        auto const size = expected.size();

        // Two bytes more than needed: they are left alone, and are what remains
        Bytes buffer(size + 2, kFill);
        std::span<std::uint8_t> out{buffer};
        ASSERT_TRUE(varint::write(out, value)) << "value " << value;

        EXPECT_EQ(out.data(), buffer.data() + size) << "value " << value;
        EXPECT_EQ(out.size(), 2u) << "value " << value;
        EXPECT_EQ(
            Bytes(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(size)), expected)
            << "value " << value;
        EXPECT_EQ(buffer[size], kFill) << "value " << value;
        EXPECT_EQ(buffer[size + 1], kFill) << "value " << value;

        // Exactly enough: nothing remains
        Bytes exact(size, kFill);
        out = exact;
        ASSERT_TRUE(varint::write(out, value)) << "value " << value;
        EXPECT_TRUE(out.empty()) << "value " << value;
        EXPECT_EQ(exact, expected) << "value " << value;
    }
}

TEST(Varint, write_needs_enough_room)
{
    static constexpr std::uint8_t kFill = 0xAA;

    for (auto const value : {std::uint64_t{0}, std::uint64_t{127}, std::uint64_t{16129}, kMaxValue})
    {
        // One byte short: nothing is written and the span does not move
        Bytes buffer(encode(value).size() - 1, kFill);
        std::span<std::uint8_t> out{buffer};

        EXPECT_FALSE(varint::write(out, value)) << "value " << value;
        EXPECT_EQ(out.data(), buffer.data()) << "value " << value;
        EXPECT_EQ(out.size(), buffer.size()) << "value " << value;
        EXPECT_EQ(buffer, Bytes(buffer.size(), kFill)) << "value " << value;
    }
}

TEST(Varint, read_advances_past_the_varint)
{
    for (auto const value : {std::uint64_t{0}, std::uint64_t{126}, std::uint64_t{127}, kMaxValue})
    {
        auto bytes = encode(value);
        auto const size = bytes.size();

        // Whatever follows is not part of the varint, and is what remains
        bytes.push_back(0xFF);
        bytes.push_back(0x00);

        std::span<std::uint8_t const> in{bytes};
        EXPECT_EQ(varint::read(in), value) << "value " << value;
        EXPECT_EQ(in.data(), bytes.data() + size) << "value " << value;
        EXPECT_EQ(in.size(), 2u) << "value " << value;
    }
}

TEST(Varint, rejects_empty_and_truncated)
{
    EXPECT_EQ(decode({}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0x80}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0xFE, 0xFE}), std::nullopt);

    // Every proper prefix of a multi-byte encoding ends in a continuation byte
    for (auto const value : {std::uint64_t{127}, std::uint64_t{16129}, kMaxValue})
    {
        auto const bytes = encode(value);
        for (std::size_t length = 0; length != bytes.size(); ++length)
        {
            EXPECT_EQ(decode(std::span(bytes).first(length)), std::nullopt)
                << "value " << value << ", length " << length;
        }
    }
}

TEST(Varint, rejects_digit_127)
{
    // 127 written as a single digit instead of as 80 01
    EXPECT_EQ(decode(Bytes{0x7F}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0xFF, 0x01}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0x80, 0x7F}), std::nullopt);

    // In any position of a longer encoding
    auto const bytes = encode(pow127(kMaxExponent));
    ASSERT_EQ(bytes.size(), varint::kMaxBytes);
    for (std::size_t i = 0; i != bytes.size(); ++i)
    {
        auto corrupt = bytes;
        corrupt[i] |= kDigitMask;
        EXPECT_EQ(decode(corrupt), std::nullopt) << "position " << i;
    }
}

TEST(Varint, rejects_non_minimal)
{
    // A zero in the most significant digit
    EXPECT_EQ(decode(Bytes{0x80, 0x00}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0x81, 0x00}), std::nullopt);
    EXPECT_EQ(decode(Bytes{0x81, 0x80, 0x00}), std::nullopt);
}

TEST(Varint, rejects_overlong)
{
    // The last byte is the eleventh
    Bytes bytes(varint::kMaxBytes, 0x81);
    bytes.push_back(0x01);
    EXPECT_EQ(decode(bytes), std::nullopt);
}

TEST(Varint, rejects_overflow)
{
    // The largest value fills the buffer. It is kept in an array, and not in
    // the vector that encode() returns, so that its size is a constant.
    std::array<std::uint8_t, varint::kMaxBytes> largest{};
    std::span<std::uint8_t> unused{largest};

    ASSERT_TRUE(varint::write(unused, kMaxValue));
    ASSERT_TRUE(unused.empty());

    ASSERT_EQ(decode(largest), (Decoded{.value = kMaxValue, .size = varint::kMaxBytes}));

    // 2^64: the lowest digit of 2^64 - 1 is 1, so adding one does not carry
    ASSERT_EQ(largest[0], 0x81);
    auto next = largest;
    next[0] = 0x82;
    EXPECT_EQ(decode(next), std::nullopt);

    // A larger most significant digit
    auto larger = largest;
    ++larger.back();
    EXPECT_EQ(decode(larger), std::nullopt);

    // 127^10 - 1: every digit is 126
    Bytes all(varint::kMaxBytes, 0xFE);
    all.back() = 0x7E;
    EXPECT_EQ(decode(all), std::nullopt);
}

// varint::read() accepts exactly the byte sequences that varint::write()
// produces. This checks every one and two byte input, and every value that
// fits in two bytes.
TEST(Varint, accepts_only_canonical_encodings)
{
    static constexpr unsigned kByteValues = 256;

    std::size_t mismatches = 0;

    auto const check = [&mismatches](Bytes const& input) {
        if (auto const result = decode(input))
        {
            auto const consumed = std::span{input}.first(result->size);

            // Whatever was accepted must be the encoding of the value it gave
            if (!std::ranges::equal(encode(result->value), consumed))
                ++mismatches;
        }
    };

    for (unsigned first = 0; first != kByteValues; ++first)
    {
        check({static_cast<std::uint8_t>(first)});

        for (unsigned second = 0; second != kByteValues; ++second)
            check({static_cast<std::uint8_t>(first), static_cast<std::uint8_t>(second)});
    }
    EXPECT_EQ(mismatches, 0u);

    // In the other direction: everything that is written is read back
    for (std::uint64_t value = 0; value != pow127(2); ++value)
    {
        auto const bytes = encode(value);
        if (decode(bytes) != Decoded{.value = value, .size = bytes.size()})
            ++mismatches;
    }
    EXPECT_EQ(mismatches, 0u);
}
