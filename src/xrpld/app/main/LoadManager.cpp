#include <xrpld/app/main/LoadManager.h>

#include <xrpld/app/main/Application.h>
#include <xrpld/app/main/Watchdog.h>
#include <xrpld/core/Config.h>

#include <xrpl/basics/Log.h>
#include <xrpl/basics/contract.h>
#include <xrpl/beast/clock/basic_seconds_clock.h>
#include <xrpl/beast/core/CurrentThreadName.h>
#include <xrpl/beast/utility/Journal.h>
#include <xrpl/core/Job.h>
#include <xrpl/core/JobQueue.h>
#include <xrpl/json/to_string.h>  // IWYU pragma: keep
#include <xrpl/server/LoadFeeTrack.h>
#include <xrpl/server/NetworkOPs.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <thread>

namespace xrpl {

LoadManager::LoadManager(Application& app, beast::Journal journal) : app_(app), journal_(journal)
{
}

LoadManager::~LoadManager()
{
    try
    {
        stop();
    }
    catch (std::exception const& ex)
    {
        // Swallow any exception in a destructor.
        JLOG(journal_.warn()) << "std::exception in ~LoadManager.  " << ex.what();
    }
}

void
LoadManager::start()
{
    if (!run_.exchange(true, std::memory_order_relaxed))
    {
        thread_ = std::thread([this] {
            beast::setCurrentThreadName("LoadManager");

            using namespace std::chrono_literals;

            // Limits how often we log (and dump the job queue) while
            // overloaded.
            static constexpr auto kOverloadLogInterval = 60s;

            // Backdated by one interval so the first overload event always
            // logs.
            auto lastOverloadLog = beast::BasicSecondsClock::now() - kOverloadLogInterval;

            auto const checkOverload = [this, &lastOverloadLog] {
                if (app_.getJobQueue().isOverloaded())
                {
                    if (auto const now = beast::BasicSecondsClock::now();
                        now - lastOverloadLog >= kOverloadLogInterval)
                    {
                        JLOG(journal_.info())
                            << "Raising local fee (JQ overload): " << app_.getJobQueue().getJson(0);
                        lastOverloadLog = now;
                    }

                    return app_.getFeeTrack().raiseLocalFee();
                }

                return app_.getFeeTrack().lowerLocalFee();
            };

            // When this is not set the local fee is left alone; the stall
            // checks still run.
            bool const updateLocalFee = app_.config().localLoadFeeUpdatesEnabled;

            auto t = beast::BasicSecondsClock::now();

            while (run_.load(std::memory_order_relaxed))
            {
                // Escalation thresholds, denominated in observation ticks (the
                // loop runs at 1 Hz, so nominally seconds).
                static constexpr std::uint64_t kReportingInterval = 10;
                static constexpr std::uint64_t kFatalLogLimit = 90;
                static constexpr std::uint64_t kLogicErrorLimit = 600;

                // Check for stalls first: this must not sit behind anything
                // that could itself block on a wedge (e.g. the fee check below,
                // which takes JobQueue and LoadFeeTrack locks).
                if (auto const stalled = app_.watchdog().observe(); stalled >= kReportingInterval)
                {
                    // stalled advances exactly once per observation, so this
                    // modulo reliably fires every kReportingInterval ticks.
                    if ((stalled % kReportingInterval) == 0)
                    {
                        if (stalled < kFatalLogLimit)
                        {
                            JLOG(journal_.warn())
                                << "Server stalled for " << stalled << " seconds.";

                            if (app_.getJobQueue().isOverloaded())
                            {
                                JLOG(journal_.warn())
                                    << "JobQueue: " << app_.getJobQueue().getJson(0);
                            }
                        }
                        else
                        {
                            JLOG(journal_.fatal())
                                << "Server stalled for " << stalled << " seconds.";
                            JLOG(journal_.fatal()) << "JobQueue: " << app_.getJobQueue().getJson(0);
                        }
                    }

                    // The stall has gone on long enough for us to conclude that
                    // the server is wedged. Terminate unconditionally.
                    if (stalled >= kLogicErrorLimit)
                        logicError("Fatal server stall detected");
                }

                // Instead of posting a job, we should have a way for NetworkOPs
                // to subscribe to the load manager to intercept this event.
                //
                // The change is reported from a job, so that a stall which
                // holds the TxQ lock cannot block this thread or its stall
                // checks. NetworkOPs outlives every job, and the queue only
                // refuses jobs once it starts to stop.
                if (updateLocalFee && checkOverload())
                {
                    app_.getJobQueue().addJob(
                        JobType::ClientFeeChange, "ReportFee", [&ops = app_.getOPs()] {
                            ops.reportFeeChange();
                        });
                }

                // After a late wakeup, wait a full interval from now instead
                // of replaying every missed tick back to back, which would
                // raise the fee several times at once.
                t += 1s;

                if (auto const now = beast::BasicSecondsClock::now(); t < now)
                    t = now + 1s;

                std::this_thread::sleep_until(t);
            }
        });
    }
}

void
LoadManager::stop()
{
    run_.store(false, std::memory_order_relaxed);

    if (thread_.joinable())
        thread_.join();
}

}  // namespace xrpl
