#include <xrpl/nodestore/detail/DatabaseNodeImp.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/base_uint.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstdint>
#include <exception>
#include <functional>
#include <span>
#include <utility>

namespace xrpl::node_store {

void
DatabaseNodeImp::store(
    NodeObjectType type,
    std::span<std::uint8_t const> data,
    UInt256 const& hash,
    std::uint32_t)
{
    storeStats(1, data.size());

    auto obj = NodeObject::createObject(type, data, hash);
    backend_->store(obj);

    // If the entry already existed in the cache, replace it only if it was
    // a negative entry.
    (void)cache_.canonicalize(
        std::move(obj), [](NodeObject const& n) { return n.type() == NodeObjectType::Dummy; });
}

void
DatabaseNodeImp::asyncFetch(
    UInt256 const& hash,
    std::uint32_t ledgerSeq,
    std::function<void(boost::intrusive_ptr<NodeObject> const&)>&& callback)
{
    if (auto obj = cache_.fetch(hash); obj)
    {
        if (obj->type() == NodeObjectType::Dummy)
            obj.reset();

        callback(obj);
        return;
    }

    Database::asyncFetch(hash, ledgerSeq, std::move(callback));
}

void
DatabaseNodeImp::sweep(SweepPool& pool)
{
    cache_.trim(pool);
}

boost::intrusive_ptr<NodeObject>
DatabaseNodeImp::fetchNodeObject(
    UInt256 const& hash,
    std::uint32_t,
    FetchReport& fetchReport,
    bool duplicate)
{
    auto nodeObject = cache_.fetch(hash);

    if (nodeObject != nullptr && nodeObject->type() == NodeObjectType::Dummy)
    {
        JLOG(j_.trace()) << "fetchNodeObject " << hash << ": negative cache entry found";
        return nullptr;
    }

    if (nodeObject == nullptr)
    {
        JLOG(j_.trace()) << "fetchNodeObject " << hash << ": looking up in backend";

        Status status = Status::Ok;
        try
        {
            status = backend_->fetch(hash, &nodeObject);
        }
        catch (std::exception const& e)
        {
            JLOG(j_.fatal()) << "fetchNodeObject " << hash
                             << ": Exception fetching from backend: " << e.what();
            throw;
        }

        switch (status)
        {
            case Status::Ok:
                XRPL_ASSERT(
                    nodeObject != nullptr,
                    "xrpl::node_store::DatabaseNodeImp::fetchNodeObject : backend returned "
                    "success and an object");
                nodeObject = cache_.canonicalize(std::move(nodeObject));
                break;

            case Status::NotFound:
                XRPL_ASSERT(
                    nodeObject == nullptr,
                    "xrpl::node_store::DatabaseNodeImp::fetchNodeObject : backend returned "
                    "'not found' and no object");

                {
                    auto entry = cache_.canonicalize(
                        NodeObject::createObject(NodeObjectType::Dummy, {}, hash));

                    if (entry->type() != NodeObjectType::Dummy)
                        nodeObject = std::move(entry);
                }

                break;

            case Status::DataCorrupt:
                JLOG(j_.fatal()) << "fetchNodeObject " << hash << ": nodestore data is corrupted";
                break;

            default:
                JLOG(j_.warn()) << "fetchNodeObject " << hash << ": backend returns unknown result "
                                << static_cast<int>(status);
                break;
        }
    }

    if (nodeObject)
        fetchReport.wasFound = true;

    return nodeObject;
}

}  // namespace xrpl::node_store
