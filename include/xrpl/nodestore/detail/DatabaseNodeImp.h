#pragma once

#include <xrpl/basics/base_uint.h>
#include <xrpl/basics/contract.h>
#include <xrpl/basics/safe_cast.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/beast/utility/instrumentation.h>
#include <xrpl/config/BasicConfig.h>
#include <xrpl/config/Constants.h>
#include <xrpl/nodestore/Backend.h>
#include <xrpl/nodestore/Database.h>
#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/detail/DatabaseCache.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace xrpl::node_store {

class DatabaseNodeImp : public Database
{
public:
    DatabaseNodeImp() = delete;
    DatabaseNodeImp(DatabaseNodeImp const&) = delete;
    DatabaseNodeImp&
    operator=(DatabaseNodeImp const&) = delete;

    DatabaseNodeImp(
        Scheduler& scheduler,
        int readThreads,
        std::shared_ptr<Backend> backend,
        Section const& config,
        beast::Journal j)
        : Database(scheduler, readThreads, config, j)
        , cache_(
              j,
              [&config]() -> std::uint32_t {
                  if (!config.exists(Keys::kCacheSize))
                      return 0;

                  auto const cs = get<int>(config, Keys::kCacheSize);

                  if (!std::in_range<std::uint32_t>(cs))
                      Throw<std::runtime_error>("Specified negative value for cache_size");

                  return checkedCast<std::uint32_t>(cs);
              }())
        , backend_(std::move(backend))
    {
        XRPL_ASSERT(
            backend_,
            "xrpl::node_store::DatabaseNodeImp::DatabaseNodeImp : non-null "
            "backend");
    }

    ~DatabaseNodeImp() override
    {
        stop();
    }

    std::string
    getName() const override
    {
        return backend_->getName();
    }

    std::int32_t
    getWriteLoad() const override
    {
        return backend_->getWriteLoad();
    }

    void
    importDatabase(Database& source) override
    {
        importInternal(*backend_, source);
    }

    void
    store(
        NodeObjectType type,
        std::span<std::uint8_t const> data,
        UInt256 const& hash,
        std::uint32_t) override;

    bool
    isSameDB(std::uint32_t, std::uint32_t) override
    {
        // only one database
        return true;
    }

    void
    sync() override
    {
        backend_->sync();
    }

    void
    asyncFetch(
        UInt256 const& hash,
        std::uint32_t ledgerSeq,
        std::function<void(boost::intrusive_ptr<NodeObject> const&)>&& callback) override;

    void
    sweep(SweepPool& pool) override;

private:
    // Cache for database objects. A cache that was not given a size holds
    // nothing, so there is no need to check before using it.
    NodeObjectCache cache_;

    // Persistent key/value storage
    std::shared_ptr<Backend> backend_;

    boost::intrusive_ptr<NodeObject>
    fetchNodeObject(UInt256 const& hash, std::uint32_t, FetchReport& fetchReport, bool duplicate)
        override;

    void
    forEach(std::function<void(boost::intrusive_ptr<NodeObject>)> f) override
    {
        backend_->forEach(f);
    }
};

}  // namespace xrpl::node_store
