#pragma once

// Performance U9.1 — the bridge that actually takes the command out of the UI thread.
//
// `u9p_scheduler` is the policy (when may a job start, may its result be published, may it
// be cancelled) and is pure.  This is the machinery around it: one worker thread, one
// cancellation token per job, and a delivery step that hands the result back to the
// owning thread through a `Poster`.
//
// Four properties are why the editor stops freezing, and each is enforced here rather than
// documented:
//
//   * **submit never runs work**: it stores the payload, wakes the worker and returns.  The
//     test asserts this with a runner that sleeps;
//   * **delivery happens on the poster's thread, never inline**: the worker calls
//     `Poster([]{ ... })` and the completion runs there, so the caller's thread applies the
//     result with no locks held;
//   * **a result is delivered only if the publish gate accepted it**: a stale, cancelled or
//     timed-out job still delivers a *decision* (so the UI can explain itself) but the
//     decision says `published:false` and carries the reason;
//   * **shutdown is quiet**: after `Shutdown()` no completion runs, and the thread is
//     joined.  A view that is closing therefore cannot call into a half-destroyed window.
//
// One worker thread, not a pool: the only concurrency the plan actually asks for here is
// "draft writes serialised per project", and one editor page owns one project.  Priority
// therefore decides *start* order, not preemption - an interactive job submitted while a
// synthesis runs waits for it, and the scheduler's queue keeps the newer request from being
// lost in the meantime.

#include <functional>
#include <memory>
#include <string>

#include "nlohmann/json.hpp"

#include "graph_edit/engine.h"

namespace sigflow::graph_edit::perf {

using Json = nlohmann::json;

inline constexpr const char* kWorkerSchema = "sigflow.ir/perf-worker/1";

class AsyncBridge {
public:
    struct Config {
        int debounce_ms = 200;
        int queue_cap = 32;
        int timeout_ms = 300000;
        // How long Shutdown() waits for a runner that cannot be interrupted (a child process
        // in an uninterruptible pass).  After this the thread is detached and its state is
        // deliberately leaked: a crash on close is worse than a few kilobytes.
        int shutdown_wait_ms = 2000;
    };

    // Runs one command off the UI thread.  `cancel` is checked cooperatively: a runner that
    // cannot be interrupted (a child process doing an uninterruptible pass) may ignore it,
    // and the gate discards whatever it produces.
    using Runner = std::function<Json(const Json& task, CancellationToken* cancel)>;
    // Queues `work` to the owning thread.  Must be thread-safe and must not run inline.
    using Poster = std::function<void(std::function<void()>)>;
    // Receives the scheduler's decision on the owning thread:
    //   {"decision":"published"|"discarded"|"cancelled"|"failed"|"timed_out",
    //    "published":bool, "job_id":n, "reason":"...", "result":{...}}
    using Completion = std::function<void(const Json& decision)>;

    AsyncBridge(Config config, Runner runner, Poster poster);
    ~AsyncBridge();
    AsyncBridge(const AsyncBridge&) = delete;
    AsyncBridge& operator=(const AsyncBridge&) = delete;

    // The project's current identity: {session_epoch, snapshot_digest, draft_revision,
    // generation}.  Bumping `generation` invalidates every job submitted before it.
    Json SetCurrent(const std::string& project, const Json& identity);

    // `identity` carries the same four fields as SetCurrent.  Returns
    // {"accepted":true,"job_id":n} or {"accepted":false,"reason":...}.
    Json Submit(const std::string& kind, const std::string& project, const Json& identity,
                Json payload, Completion on_done);

    // The shown graph no longer matches the draft (the file changed on disk, the tool version
    // moved).  Not a job, but the same consequence.
    Json Invalidate(const std::string& project, const std::string& reason);

    // Cancels every queued or running job of `project` whose generation is <= the given one,
    // so a keystroke's cancel cannot touch a job submitted after it.
    Json CancelGeneration(const std::string& project, int max_generation);

    // Timeouts.  Call from the owning thread's timer.
    Json Tick();

    Json State() const;
    Json Counters() const;
    bool Busy() const;
    // Stops delivering and joins the worker.  Never throws, and never blocks longer than
    // Config::shutdown_wait_ms: past that the thread is detached and leaks rather than reading
    // a half-destroyed page.
    void Shutdown();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace sigflow::graph_edit::perf
