#include <xrpl/nodestore/NodeObject.h>

#include <xrpl/basics/SlabAllocator.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/utility/instrumentation.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>

namespace xrpl {

namespace {

// The sizes below were derived from the observed distribution of the
// relevant data in production (as of May 30, 2026).
//
// The distribution is sharply peaked with 4 regions accounting for a
// little over 98% of all allocations:
//
// 1. ~38% of entries: precisely 40 bytes
//    (Negative cache/NodeObjectType::Dummy entries with no payload.)
// 2. ~35% of entries: precisely 556 bytes
//    (Compressed SHAMap Inner Nodes with a 516 byte payload.)
// 3. ~14% of entries: between 130 and 200 bytes.
// 4.  ~9% of entries: between 250 and 310 bytes.
//
// The size classes have been selected carefully, to snugly cover the
// peaks, minimizing memory slack and resource usage while maximizing
// performance and efficiency. Anything larger comes from the heap.
// clang-format off
constinit slab::Allocator<NodeObject, slab::HeapFallback,
    slab::Config<100'000>,
    slab::Config< 40'000, 160>,
    slab::Config< 20'000, 280>,
    slab::Config< 15'000, 520>
> gSlabber;
// clang-format on

}  // namespace

void
intrusive_ptr_add_ref(NodeObject const* p) noexcept
{
    std::uint16_t cur = p->refcount_.load(std::memory_order_relaxed);

    do
    {
        XRPL_ASSERT(cur != 0, "xrpl::intrusive_ptr_add_ref : nonzero NodeObject refcount");

        // In the (effectively impossible) event that the count is
        // saturated, we treat this object as pinned: it will not
        // be deallocated during the lifetime of the process.
        if (cur == std::numeric_limits<std::uint16_t>::max()) [[unlikely]]
            return;
    } while (!p->refcount_.compare_exchange_weak(
        cur,
        static_cast<std::uint16_t>(cur + 1),
        std::memory_order_relaxed,
        std::memory_order_relaxed));
}

void
intrusive_ptr_release(NodeObject const* p) noexcept
{
    XRPL_ASSERT(p != nullptr, "xrpl::intrusive_ptr_release : non-null NodeObject");

    std::uint16_t cur = p->refcount_.load(std::memory_order_relaxed);

    do
    {
        XRPL_ASSERT(cur != 0, "xrpl::intrusive_ptr_release : nonzero NodeObject refcount");

        // If the reference count is saturated, we have lost track of
        // how many holders we have. This event is extremely unlikely
        // and if it happens, we simply never release.
        if (cur == std::numeric_limits<std::uint16_t>::max()) [[unlikely]]
            return;
    } while (!p->refcount_.compare_exchange_weak(
        cur,
        static_cast<std::uint16_t>(cur - 1),
        std::memory_order_acq_rel,
        std::memory_order_relaxed));

    if (cur == 1)
    {
        auto const size = p->size();

        // The NodeObject destructor isn't trivial (because the destructor
        // for CountedObject isn't) so we can't avoid calling it here, but
        // plan for a future where we might not need to.
        if constexpr (!std::is_trivially_destructible_v<NodeObject>)
            std::destroy_at(p);

        // The allocator falls back to the heap for anything its slabs
        // cannot serve, so it can release every pointer it handed out.
        if (!gSlabber.deallocate(p, size)) [[unlikely]]
            UNREACHABLE("xrpl::intrusive_ptr_release : NodeObject deallocation failed");
    }
}

NodeObject::NodeObject(NodeObjectType type, std::span<std::uint8_t const> data, UInt256 const& hash)
    : refcount_(1), type_(type), hash_(hash)
{
    XRPL_ASSERT(
        data.empty() == (type == NodeObjectType::Dummy),
        "xrpl::NodeObject::NodeObject : empty data iff dummy type");

    if (!std::in_range<decltype(size_)>(data.size())) [[unlikely]]
        logicError("NodeObject: data size out of range");

    size_ = static_cast<decltype(size_)>(data.size());

    if (size_ != 0)
    {
        std::memcpy(
            reinterpret_cast<std::uint8_t*>(this) + sizeof(NodeObject), data.data(), data.size());
    }
}

boost::intrusive_ptr<NodeObject>
NodeObject::createObject(
    NodeObjectType type,
    std::span<std::uint8_t const> data,
    UInt256 const& hash)
{
    // We do not increment the reference count here because the
    // constructor of NodeObject explicitly sets it to 1.
    if (auto* const raw = gSlabber.allocate(data.size())) [[likely]]
        return {new (raw) NodeObject{type, data, hash}, false};

    Throw<std::bad_alloc>();
}

}  // namespace xrpl
