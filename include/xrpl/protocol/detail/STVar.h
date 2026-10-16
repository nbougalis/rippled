#pragma once

#include <xrpl/basics/CountedObject.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/protocol/SField.h>
#include <xrpl/protocol/STBase.h>
#include <xrpl/protocol/Serializer.h>

#include <boost/align/aligned_alloc.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <tuple>
#include <type_traits>
#include <utility>

namespace xrpl::detail {

struct DefaultObjectT
{
    explicit DefaultObjectT() = default;
};

struct NonPresentObjectT
{
    explicit NonPresentObjectT() = default;
};

inline constexpr DefaultObjectT kDefaultObject{};
inline constexpr NonPresentObjectT kNonPresentObject{};

// Concept to constrain STVar constructors, which
// instantiate ST* types from SerializedTypeID
template <typename... Args>
concept ValidConstructSTArgs =
    (std::is_same_v<std::tuple<std::remove_cvref_t<Args>...>, std::tuple<SField>> ||
     std::is_same_v<std::tuple<std::remove_cvref_t<Args>...>, std::tuple<SerialIter, SField>>);

/**
 * A "variant" that can hold any STBase-derived object.
 *
 * An STVar is a buffer of @c kMaxSize bytes and nothing else. An object
 * that fits in the buffer is constructed there. Anything larger will be
 * allocated on the heap, and the buffer just holds a pointer to it. The
 * STVar owns and manages its heap storage. Polymorphic copy and move is
 * done via STBase::copy and STBase::move, which construct the object in
 * the storage that the STVar gives them.
 *
 * No member records which of the two it is: the first word of the
 * buffer does.
 *
 *     Object           First word           Second word
 *     in the buffer    its vptr, not zero   part of the object
 *     on the heap      zero                 pointer to the object
 *     none             zero                 null
 *
 * In the last two cases the buffer holds a HeapRef.
 *
 * This relies on the layout of the objects, which the C++ standard says
 * nothing about. But every object we hold derives from STBase which has
 * virtual functions and no base class. But under the ABIs that we build
 * for, an object whose STBase subobject comes first will have a vptr at
 * offset zero, and a vptr is never null. This lets us save 8 bytes that
 * we would otherwise need in evry STVar to point to the object.
 *
 * An STVar holds no object only after it has been moved from, wherever
 * its object was. It can then be destroyed, assigned to, copied and
 * moved, but there is no object to access.
 *
 * @note STVar does not preserve the concrete type of the contained
 *       object statically. Access is through a reference to STBase
 *       via get() and dynamic_cast at the call site.
 *
 * @see STBase::copy, STBase::move, STObject
 */
class STVar : public CountedObject<STVar>
{
public:
    /**
     * The size of the largest object that is held in place.
     *
     * A larger buffer lets more types avoid an allocation, but it makes
     * every STVar bigger. Most common ST* types fit in 48 bytes, except
     * for types like STIssue and STAmount (which is heavily used) at 64
     * and 80 bytes respectively), and a few special types that are much
     * larger (e.g. STValidation).
     *
     * The precise size is a trade-off: a 48-byte buffer would save 32
     * bytes in every STVar, at the cost of requiring an allocation if
     * we had to store a larger type and of wasting 32 of the 48 bytes
     * of the internal buffer.
     *
     * Most STVar instances are elements of an std::vector, so the cost
     * of allocating them is amortized over the vector.
     */
    static constexpr std::size_t kMaxSize = 80;

private:
    static constexpr std::uintptr_t kZero = 0;

    /**
     * What the buffer holds when the object is not in it.
     *
     * The layout of this class must not be changed without understanding
     * the implications of doing so.
     */
    struct alignas(STBase) HeapRef
    {
        /**
         * Zero, where an object in the buffer has its vptr.
         *
         * Nothing reads this member by name. Which of the two the buffer
         * holds is not known until its first word has been looked at, and
         * to look at it as this member when it is the vptr of an object
         * would be undefined behavior.
         */
        std::uintptr_t const zero = kZero;

        /**
         * The object on the heap, or null if there is no object.
         */
        STBase* const object;

        explicit HeapRef(STBase* o) noexcept : object(o)
        {
        }
    };

    static_assert(std::is_standard_layout_v<HeapRef>);

    static_assert(
        std::is_trivially_destructible_v<HeapRef>,
        "A HeapRef is replaced by constructing something else over it");

    /**
     * Our SBO buffer
     *
     * This contains either the object itself, or a HeapRef that leads to
     * it.
     *
     * It is intentionally left uninitialized here.
     */
    alignas(STBase) std::byte d_[kMaxSize];

    static_assert(
        std::is_polymorphic_v<STBase>,
        "STBase must have a vptr: it is how STVar recognizes an object in its buffer");

    static_assert(
        sizeof(HeapRef) <= kMaxSize && alignof(HeapRef) == alignof(STBase),
        "The buffer must be able to hold a HeapRef");

    /**
     * The HeapRef in the buffer, or null if the buffer holds the object itself.
     */
    [[nodiscard]] HeapRef const*
    heapRef() const noexcept
    {
        // The first word of the buffer is either the vptr of an object that
        // lives in the buffer (which is never nullptr), or the literal zero
        // from the HeapRef object that lives there.
        //
        // Because the aliasing rules require an object to be accessed only
        // through its own type or as raw bytes, and we don't know the kind
        // of object that lives there, we must do it as bytes. The compiler
        // will optimize this for us.
        if (std::memcmp(d_, &kZero, sizeof(kZero)) != 0)
            return nullptr;

        return std::launder(reinterpret_cast<HeapRef const*>(d_));
    }

    /**
     * Make the buffer refer to an object on the heap, or to none.
     *
     * @param p The object, or null.
     * @pre No object is in the buffer.
     */
    void
    setHeapObject(STBase* p) noexcept
    {
        std::construct_at(reinterpret_cast<HeapRef*>(d_), p);
    }

    /**
     * A pointer to the object, wherever it is, or null if there is none.
     */
    [[nodiscard]] auto*
    object(this auto&& self) noexcept
    {
        using Object = std::conditional_t<
            std::is_const_v<std::remove_reference_t<decltype(self)>>,
            STBase const,
            STBase>;

        if (auto ret = self.heapRef())
            return static_cast<Object*>(ret->object);

        return std::launder(reinterpret_cast<Object*>(self.d_));
    }

    /**
     * Destroy the object, if there is one, wherever it is.
     *
     * The buffer is left without a meaning: it holds neither an object
     * nor a HeapRef until one is put there.
     */
    void
    destroy() noexcept
    {
        // Whether the object is on the heap must be found out before it
        // is destroyed: the first word of the buffer means nothing after.
        if (STBase* const obj = object(); obj != nullptr)
        {
            std::destroy_at(obj);

            if (static_cast<void const*>(obj) != static_cast<void const*>(d_))
                boost::alignment::aligned_free(obj);
        }
    }

    /**
     * Take the object that `other` holds, if any, and leave it holding nothing.
     *
     * @param other The STVar whose object (if any) we are about to take.
     *
     * @pre We do not currently hold an object and our buffer is free to be
     *      written.
     */
    void
    take(STVar& other) noexcept
    {
        if (auto const* ref = other.heapRef())
        {
            setHeapObject(ref->object);
            other.setHeapObject(nullptr);
            return;
        }

        // The object is in the buffer of `other` and gets moved into our
        // buffer (we know that it fits).
        [[maybe_unused]] std::size_t const size = other.object()->move(d_);

        XRPL_ASSERT(size <= kMaxSize, "xrpl::detail::STVar::take : object fits in the buffer");

        // What is left of `other` is destroyed now, so that an instance
        // that has been moved from holds no object.
        other.destroy();
        other.setHeapObject(nullptr);
    }

public:
    ~STVar()
    {
        destroy();
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    STVar(STVar const& other) : CountedObject(other)
    {
        if (auto const obj = other.object(); obj != nullptr)
        {
            place([obj](std::span<std::byte> storage) { return obj->copy(storage); });
            return;
        }

        setHeapObject(nullptr);
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    STVar(STVar&& other) noexcept
    {
        take(other);
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    STVar(STBase const& t)
    {
        place([&t](std::span<std::byte> storage) { return t.copy(storage); });
    }

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init,cppcoreguidelines-rvalue-reference-param-not-moved)
    STVar(STBase&& t)
    {
        place([&t](std::span<std::byte> storage) { return t.move(storage); });
    }

    STVar(DefaultObjectT, SField const& name);
    STVar(NonPresentObjectT, SField const& name);
    STVar(SerialIter& sit, SField const& name, std::size_t depth = 0);

    /**
     * Unified copy/move assignment.
     *
     * The argument is taken by value, so what is assigned has been copied
     * or moved out of its source, into `other`, before the object we hold
     * is destroyed.
     *
     * @param other the object that is being assigned to us.
     */
    STVar&
    operator=(STVar other) noexcept
    {
        destroy();
        take(other);
        return *this;
    }

    [[nodiscard]] auto&
    get(this auto&& self)
    {
        // A const STVar gives access to a const object.
        auto* const obj = self.object();

        XRPL_ASSERT(obj != nullptr, "xrpl::detail::STVar::get : holds an object");

        return *obj;
    }

    [[nodiscard]] auto&
    operator*(this auto&& self)
    {
        return self.get();
    }

    [[nodiscard]] auto*
    operator->(this auto&& self)
    {
        return &self.get();
    }

    template <class T, class... Args>
        requires std::derived_from<T, STBase>
    friend STVar
    makeStvar(Args&&... args);

private:
    /**
     * Construct a T from `args`, for makeStvar().
     *
     * The object is constructed by a constructor of STVar, and not in an
     * STVar that exists already: if the constructor of T throws part of
     * the way through, there is then no STVar left to destroy, with a
     * first word that has no meaning.
     */
    template <class T, class... Args>
        requires std::derived_from<T, STBase>
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init)
    explicit STVar(std::in_place_type_t<T>, Args&&... args)
    {
        construct<T>(std::forward<Args>(args)...);
    }

    STVar(SerializedTypeID id, SField const& name);

    /**
     * Construct an object in this STVar: in the buffer if it fits there,
     * and otherwise in storage allocated for it.
     *
     * This is the only place where storage for an object is allocated.
     *
     * The buffer is offered to `into` first. If the object does not fit
     * in it, `into` constructs nothing and returns the size of the
     * object: storage of that size is then allocated, and offered in
     * turn. If `into` throws, that storage is freed.
     *
     * @param into Given storage, constructs the object at the start of it
     *             if it fits there, and returns the size of the object
     *             either way. STBase::copy and STBase::move do that.
     * @pre This STVar holds no object.
     */
    template <std::invocable<std::span<std::byte>> Into>
    void
    place(Into&& into)
    {
        std::size_t const size = into(std::span<std::byte>(d_));

        if (size <= kMaxSize)
        {
            XRPL_ASSERT(
                heapRef() == nullptr,
                "xrpl::detail::STVar::place : object in the buffer has a vptr");
            return;
        }

        auto const storage = [size] -> std::span<std::byte> {
            if (auto* const p = boost::alignment::aligned_alloc(alignof(STBase), size))
                return {static_cast<std::byte*>(p), size};

            Throw<std::bad_alloc>();
        }();

        try
        {
            [[maybe_unused]] std::size_t const constructed = into(storage);

            XRPL_ASSERT(
                constructed == size,
                "xrpl::detail::STVar::place : object has the size it reported");

            // The object starts with its STBase subobject: see the description
            // of the class.
            setHeapObject(std::launder(reinterpret_cast<STBase*>(storage.data())));
        }
        catch (...)
        {
            boost::alignment::aligned_free(storage.data());
            throw;
        }
    }

    template <class T, class... Args>
        requires std::derived_from<T, STBase>
    void
    construct(Args&&... args)
    {
        static_assert(alignof(T) <= alignof(STBase), "Misaligned STBase-derived type");

        // Moving an STVar relocates an object held in its internal buffer
        // using the move constructor of T. Since the STVar's move
        // operations are noexcept, the program would terminate if that
        // constructor were to throw. Note that a type which declares a
        // copy constructor and no move constructor will be moved by
        // copying, and fails this check unless its copy constructor is
        // noexcept.
        //
        // Objects on the heap are never moved: the pointer is.
        static_assert(
            sizeof(T) > kMaxSize || std::is_nothrow_move_constructible_v<T>,
            "Types held in the internal buffer must be nothrow move constructible");

        // The contract that STBase::copy and STBase::move have with place():
        // construct the object in the storage if it fits there, and report
        // its size either way.
        place([&](std::span<std::byte> storage) {
            if (sizeof(T) <= storage.size())
            {
                [[maybe_unused]] T const* const obj = std::construct_at(
                    reinterpret_cast<T*>(storage.data()), std::forward<Args>(args)...);

                // The first word of the storage is the vptr of the object,
                // and its address is the address of the object, only if
                // the object starts with its STBase subobject.
                XRPL_ASSERT(
                    static_cast<void const*>(static_cast<STBase const*>(obj)) == storage.data(),
                    "xrpl::detail::STVar::construct : STBase subobject comes first");
            }

            return sizeof(T);
        });
    }

    /**
     * Construct the requested type according to the serialized type ID.
     *
     * As of now, the variadic args must either be:
     *   - a single SField; or
     *   - a SerialIter, followed by an SField.
     *
     * The depth is only relevant in the latter case.
     */
    template <typename... Args>
        requires ValidConstructSTArgs<Args...>
    void
    constructST(SerializedTypeID id, std::size_t depth, Args&&... arg);

    friend bool
    operator==(STVar const& lhs, STVar const& rhs)
    {
        auto const lho = lhs.object();
        auto const rho = rhs.object();

        if (lho == rho)
            return true;

        if (lho != nullptr && rho != nullptr)
            return *lho == *rho;

        return false;
    }
};

// An STVar is its buffer, and nothing else.
static_assert(std::is_standard_layout_v<STVar>, "STVar must be standard type");
static_assert(sizeof(STVar) == STVar::kMaxSize);
static_assert(alignof(STVar) == alignof(STBase));

template <class T, class... Args>
    requires std::derived_from<T, STBase>
STVar
makeStvar(Args&&... args)
{
    return STVar(std::in_place_type<T>, std::forward<Args>(args)...);
}

}  // namespace xrpl::detail
