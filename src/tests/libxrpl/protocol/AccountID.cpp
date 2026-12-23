#include <xrpl/protocol/AccountID.h>

#include <xrpl/protocol/tokens.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

using namespace xrpl;

namespace {

// The length of the longest base58 encoding of an account, in characters.
constexpr std::size_t kLongestEncoding = 34;

// The reference encoding. It does not go through the cache.
std::string
encode(AccountID const& id)
{
    return encodeBase58Token(TokenType::AccountID, id.data(), id.size());
}

// Returns an account whose bytes are all `fill`, except for bytes 18 and 19.
//
// The cache derives the slot of an account from those two bytes, so accounts
// that have both in common share a slot, whatever the size of the cache.
AccountID
makeAccount(std::uint8_t fill, std::uint8_t byte18, std::uint8_t byte19)
{
    std::array<std::uint8_t, AccountID::kBytes> raw{};
    raw.fill(fill);
    raw[18] = byte18;
    raw[19] = byte19;
    return AccountID::fromRaw(raw);
}

// Encodes `a`, then `b`, then `a` again, so that the content of the slot they
// share is replaced twice.
//
// Every account is encoded twice in a row: the first call replaces the content
// of the slot and the second call is served from it.
void
expectReplacement(AccountID const& a, AccountID const& b)
{
    ASSERT_NE(a, b);
    ASSERT_EQ(a.data()[18], b.data()[18]);
    ASSERT_EQ(a.data()[19], b.data()[19]);

    for (auto const* id : {&a, &b, &a})
    {
        auto const expected = encode(*id);

        EXPECT_EQ(toBase58(*id), expected);
        EXPECT_EQ(toBase58(*id), expected);
    }
}

}  // namespace

TEST(AccountID, base58_cache_replaces_the_account_in_a_slot)
{
    // The two accounts differ only in their first byte, which plays no part in
    // selecting the slot. Their encodings have the same length, so only the
    // comparison of the whole account can tell them apart.
    auto const a = makeAccount(0xAA, 0, 0x34);
    auto const b = makeAccount(0xBB, 0, 0x34);

    ASSERT_EQ(encode(a).size(), encode(b).size());

    expectReplacement(a, b);
    expectReplacement(b, a);
}

TEST(AccountID, base58_cache_replaces_encodings_of_different_lengths)
{
    // A stale length, or stale characters past the end of a shorter encoding,
    // would show up when a slot goes from a long encoding to a short one, and
    // back.
    //
    // Every ladder is a set of accounts that share a slot, and whose encodings
    // run from the short one of a special account to the longest there is.
    // Every pair of rungs replaces the other in the slot, in both directions.
    auto const check = [](AccountID base) {
        std::vector ladder{base};

        for (std::size_t i = 0; i != 18; ++i)
        {
            base.data()[17 - i] = 0xAA;
            ladder.push_back(base);
        }

        auto const length = [](AccountID const& id) { return encode(id).size(); };

        // The ladder must span different lengths, or it tests nothing.
        ASSERT_LT(length(ladder.front()), length(ladder.back()));
        ASSERT_EQ(length(ladder.back()), kLongestEncoding);

        for (std::size_t i = 0; i != ladder.size(); ++i)
        {
            SCOPED_TRACE(testing::Message() << "rung " << i);

            if (i != 0)
            {
                ASSERT_GT(ladder[i], ladder[i - 1]);
                ASSERT_GE(length(ladder[i]), length(ladder[i - 1]));
            }

            for (std::size_t j = i + 1; j != ladder.size(); ++j)
            {
                SCOPED_TRACE(testing::Message() << "against rung " << j);
                expectReplacement(ladder[i], ladder[j]);
            }
        }
    };

    {
        SCOPED_TRACE("ACCOUNT_ZERO");
        check(xrpAccount());
    }

    {
        SCOPED_TRACE("ACCOUNT_ONE");
        check(noAccount());
    }

    {
        auto const acct = makeAccount(0x03, 0x1E, 0x4E);
        SCOPED_TRACE(encode(acct));
        check(acct);
    }
}

