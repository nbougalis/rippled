#pragma once

#include <xrpl/beast/utility/Journal.h>

#include <atomic>
#include <thread>

namespace xrpl {

class Application;

/**
 * Monitors server health and manages load-based local fee escalation.
 *
 * LoadManager runs a dedicated background thread that wakes approximately
 * once per second to check whether the JobQueue is overloaded, and adjust
 * the server's local fee. No other production code raises or lowers that
 * fee. When Config::localLoadFeeUpdatesEnabled is false the fee is left
 * alone.
 *
 * It also checks the application's watchdog, to track how long the server
 * has gone without making forward progress. A sustained stall gets logged
 * with escalating severity, and if the stall persists, we assume that the
 * server is deadlocked and deliberately terminate it via logicError.
 *
 * The background thread is created when the @ref start method is invoked,
 * and is stopped when the @ref stop method is called (either directly or
 * automatically by the destructor).
 */
class LoadManager
{
public:
    LoadManager(Application& app, beast::Journal journal);

    LoadManager() = delete;
    LoadManager(LoadManager const&) = delete;
    LoadManager&
    operator=(LoadManager const&) = delete;

    /**
     * Destroy the manager.
     *
     * The destructor returns only after the thread has stopped.
     */
    ~LoadManager();

    //--------------------------------------------------------------------------

    /**
     * Instruct the load manager to start background operations.
     *
     * Starting the load manager when it is already running has
     * no effect.
     */
    void
    start();

    /**
     * Instruct the load manager to stop background operations.
     *
     * Returns only after the background thread has exited; one final
     * tick of work may still execute after stop is invoked.
     *
     * This may be called multiple times, but is not safe to call
     * concurrently with itself or with start().
     *
     * This is called automatically by the destructor, but manually
     * stopping allows fine-grained control.
     */
    void
    stop();

private:
    Application& app_;
    beast::Journal const journal_;

    std::atomic<bool> run_ = false;
    std::thread thread_;
};

}  // namespace xrpl
