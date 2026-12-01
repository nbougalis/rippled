#pragma once

#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Task.h>
#include <xrpl/nodestore/Types.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <condition_variable>
#include <mutex>

namespace xrpl::node_store {

/**
 * Batch-writing assist logic.
 *
 * The batch writes are performed with a scheduled task. Use of the
 * class it not required. A backend can implement its own write batching,
 * or skip write batching if doing so yields a performance benefit.
 *
 * @see Scheduler
 */
class BatchWriter : private Task
{
public:
    /**
     * This callback does the actual writing.
     */
    struct Callback
    {
        virtual ~Callback() = default;
        Callback() = default;
        Callback(Callback const&) = delete;
        Callback&
        operator=(Callback const&) = delete;

        virtual void
        writeBatch(Batch const& batch) = 0;
    };

    /**
     * Create a batch writer.
     */
    BatchWriter(Callback& callback, Scheduler& scheduler);

    /**
     * Destroy a batch writer.
     *
     * Anything pending in the batch is written out before this returns.
     */
    ~BatchWriter() override;

    /**
     * Store the object.
     *
     * This will add to the batch and initiate a scheduled task to
     * write the batch out.
     */
    void
    store(boost::intrusive_ptr<NodeObject> object);

    /**
     * Get an estimate of the amount of writing I/O pending.
     */
    int
    getWriteLoad();

private:
    void
    performScheduledTask() override;

    Callback& callback_;
    Scheduler& scheduler_;

    // We use a recursive mutex on purpose, because of reentrancy
    // concerns. For details, see BatchWriter::store.
    std::recursive_mutex writeMutex_;

    std::condition_variable_any writeCondition_;
    int writeLoad_{0};
    bool writePending_{false};
    Batch writeSet_;
};

}  // namespace xrpl::node_store
