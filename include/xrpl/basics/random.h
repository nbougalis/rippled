#pragma once

#include <xrpl/basics/safe_cast.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/beast/xor_shift_engine.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <random>
#include <ranges>
#include <span>
#include <type_traits>

namespace xrpl {

static_assert(
    std::numeric_limits<beast::XorShiftEngine::result_type>::digits >= 64,
    "The XRPL default PRNG engine must return at least 64 bits.");

namespace detail {
/**
 * An integral type randInt can return, except bool and the character types.
 *
 * The signed and unsigned char types are allowed because std::uint8_t
 * and std::int8_t are aliases for them; plain char, the charN_t types
 * and wchar_t are excluded as a matter of policy: they are characters,
 * not numbers.
 *
 * cv-qualified types are rejected, so that a qualifier cannot be used to
 * get an excluded type past the comparisons below.
 */
template <class T>
concept SomeRandIntegral = std::integral<T> && std::same_as<T, std::remove_cv_t<T>> &&
    !std::same_as<T, bool> && !std::same_as<T, char> && !std::same_as<T, wchar_t> &&
    !std::same_as<T, char8_t> && !std::same_as<T, char16_t> && !std::same_as<T, char32_t>;

/**
 * A byte-like type that randByte can return.
 *
 * Plain char and signed char are excluded: the former denotes a character,
 * and a "byte" with a sign has no sensible meaning.
 */
template <class T>
concept SomeRandByte =
    std::same_as<T, std::byte> || std::same_as<T, std::uint8_t> || std::same_as<T, unsigned char>;

/**
 * An engine whose results use every bit of their type.
 *
 * randFill copies whole results into its output, so an engine whose range
 * is narrower than its result type would leave some output bits constant.
 * std::mt19937 is one: where std::uint_fast32_t is 64 bits wide, the upper
 * half of every result is zero.
 */
template <class Engine>
concept SomeFullRangeEngine = std::uniform_random_bit_generator<Engine> && Engine::min() == 0 &&
    Engine::max() == std::numeric_limits<std::invoke_result_t<Engine&>>::max();
}  // namespace detail

/**
 * Return the default random engine.
 *
 * @warning This is NOT a cryptographically secure PRNG and MUST NOT
 *          be used to generate randomness used in the generation of
 *          keys, secure cookies, IVs, padding, etc.
 *
 * Each thread gets its own instance of the engine, which is seeded
 * randomly with 128 bits from std::random_device.
 */
inline beast::XorShiftEngine&
defaultPrng()
{
    thread_local beast::XorShiftEngine engine{[] {
        std::random_device rd;
        std::uniform_int_distribution<std::uint64_t> d{};
        auto const s = d(rd);
        auto const t = d(rd);
        return beast::XorShiftEngine{s, t};
    }()};

    return engine;
}

/**
 * Return a uniformly distributed random integer.
 *
 * @param min The smallest value to return. If not specified
 *            the value defaults to 0.
 * @param max The largest value to return. If not specified
 *            the value defaults to the largest value that
 *            can be represented.
 * @param engine The engine to draw randomness from. If not
 *            specified, the default engine is used.
 *
 * The result is cryptographically secure only when the engine
 * passed into the function is cryptographically secure.
 *
 * @note The range is always a closed interval, so calling
 *       randInt(-5, 15) can return any integer in the
 *       closed interval [-5, 15]; similarly, calling
 *       randInt(7) can return any integer in the closed
 *       interval [0, 7].
 */
/** @{ */
template <
    detail::SomeRandIntegral Integral,
    std::uniform_random_bit_generator Engine = beast::XorShiftEngine>
Integral
randInt(Integral min, Integral max, Engine& engine = defaultPrng())
{
    XRPL_ASSERT(max >= min, "xrpl::randInt : max not below min");

    // Instantiating std::uniform_int_distribution for byte or character types
    // is UB, so we use the widest type of the right signedness to instantiate
    // the distribution. The returned value lies in the requested range, so we
    // can safely narrow it.
    using WideIntegral =
        std::conditional_t<std::is_signed_v<Integral>, std::intmax_t, std::uintmax_t>;

    std::uniform_int_distribution<WideIntegral> d(
        safeCast<WideIntegral>(min), safeCast<WideIntegral>(max));

    return checkedCast<Integral>(d(engine));
}

template <
    detail::SomeRandIntegral Integral,
    std::uniform_random_bit_generator Engine = beast::XorShiftEngine>
Integral
randInt(Integral max, Engine& engine = defaultPrng())
{
    return randInt(Integral{0}, max, engine);
}

template <
    detail::SomeRandIntegral Integral = int,
    std::uniform_random_bit_generator Engine = beast::XorShiftEngine>
Integral
randInt(Engine& engine = defaultPrng())
{
    return randInt(std::numeric_limits<Integral>::max(), engine);
}
/** @} */

/**
 * Return a random byte.
 *
 * @param engine The engine to draw randomness from. If not
 *            specified, the default engine is used.
 */
template <
    detail::SomeRandByte Byte = std::uint8_t,
    std::uniform_random_bit_generator Engine = beast::XorShiftEngine>
Byte
randByte(Engine& engine = defaultPrng())
{
    return safeCast<Byte>(randInt<unsigned char>(engine));
}

/**
 * Return a random boolean value.
 *
 * @param engine The engine to draw randomness from. If not
 *            specified, the default engine is used.
 */
template <std::uniform_random_bit_generator Engine = beast::XorShiftEngine>
bool
randBool(Engine& engine = defaultPrng())
{
    return randInt(1, engine) == 1;
}

/**
 * Fill a span with random bits.
 *
 * Successive results of the engine are copied over the span's storage in
 * native byte order. If the storage is not a whole number of results, the
 * unused trailing bytes of the last result are discarded.
 *
 * @param out The elements to overwrite. To fill a container, wrap it:
 *            randFill(std::span{buffer}, engine).
 * @param engine The engine to draw randomness from. Unlike the functions
 *               above there is no default: buffers are often keys or seeds,
 *               which the default engine must not be used for.
 *
 * The result is cryptographically secure only when the engine passed into
 * the function is cryptographically secure.
 */
template <std::ranges::contiguous_range Range, detail::SomeFullRangeEngine Engine>
void
randFill(Range&& out, Engine& engine)
    requires(
        detail::SomeRandIntegral<std::ranges::range_value_t<Range>> ||
        detail::SomeRandByte<std::ranges::range_value_t<Range>>)
{
    std::span<std::byte> bytes = std::as_writable_bytes(std::span{out});

    while (!bytes.empty())
    {
        auto const value = engine();
        auto const count = std::min(bytes.size(), sizeof(value));
        std::memcpy(bytes.data(), &value, count);
        bytes = bytes.subspan(count);
    }
}

}  // namespace xrpl
