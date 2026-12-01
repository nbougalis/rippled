#include <xrpl/nodestore/detail/BatchWriter.h>

#include <xrpl/nodestore/NodeObject.h>
#include <xrpl/nodestore/Scheduler.h>
#include <xrpl/nodestore/Types.h>

#include <boost/smart_ptr/intrusive_ptr.hpp>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <utility>

namespace xrpl::node_store {

BatchWriter::BatchWriter(Callback& callback, Scheduler& scheduler)
    : callback_(callback), scheduler_(scheduler)
{
    writeSet_.reserve(kBatchWritePreallocationSize);
}

BatchWriter::~BatchWriter()
{
    // Block until any scheduled write task has fully drained.
    std::unique_lock sl(writeMutex_);

    while (writePending_)
        writeCondition_.wait(sl);
}

void
BatchWriter::store(boost::intrusive_ptr<NodeObject> object)
{
    std::unique_lock sl(writeMutex_);

    // If the batch has reached its limit, we wait until the batch
    // writer is finished:
    while (writeSet_.size() >= kBatchWritePreallocationSize)
        writeCondition_.wait(sl);

    writeSet_.emplace_back(std::move(object));

    if (!writePending_)
    {
        writePending_ = true;

        // This is why we need to use a recursive mutex here: we hold the
        // lock at this point, and if the scheduler cannot queue the task
        // it will invoke performScheduledTask synchronously, which tries
        // to acquire the mutex which we already hold.
        //
        // Long story short: do not move this call out from under the lock
        // or downgrade the mutex without first addressing the synchronous
        // fallback, otherwise we can deadlock or strand writes.
        scheduler_.scheduleTask(*this);
    }
}

int
BatchWriter::getWriteLoad()
{
    std::scoped_lock const sl(writeMutex_);

    return std::max(writeLoad_, static_cast<int>(writeSet_.size()));
}

void
BatchWriter::performScheduledTask()
{
    while (true)
    {
        Batch set;
        set.reserve(kBatchWritePreallocationSize);

        {
            std::scoped_lock const sl(writeMutex_);

            writeSet_.swap(set);
            writeLoad_ = set.size();

            // This covers both the backpressured store case and the
            // destructor waiting for writes to complete.
            writeCondition_.notify_all();

            if (set.empty())
            {
                writePending_ = false;
                return;
            }
        }

        BatchWriteReport report{};
        report.writeCount = set.size();

        auto const before = std::chrono::steady_clock::now();

        callback_.writeBatch(set);

        report.elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - before);

        scheduler_.onBatchWrite(report);
    }
}

}  // namespace xrpl::node_store
