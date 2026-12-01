#include "graph_edit/u9p_worker.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "graph_edit/u9p_scheduler.h"

namespace sigflow::graph_edit::perf {
namespace {

using Clock = std::chrono::steady_clock;

Clock::time_point g_base = Clock::now();

int NowMs() {
    return static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_base).count());
}

// The scheduler document is the single source of truth for state; these two turn a
// scheduler answer into the decision the owning thread sees.
Json DecisionFrom(const Json& scheduler, const std::string& fallback_reason) {
    Json decision = scheduler.contains("last") && scheduler["last"].is_object()
                        ? scheduler["last"]
                        : Json::object();
    if (!scheduler.value("ok", false)) {
        // A refusal from the scheduler (unknown job, not cancellable) is still a decision:
        // the caller must be told, and nothing may be published.
        decision = {{"decision", "discarded"},
                    {"published", false},
                    {"reason", scheduler["refusal"].value("message", fallback_reason)}};
    }
    return decision;
}

bool IsSchedulerDocument(const Json& value) {
    return value.is_object() && value.value("ok", false) &&
           value.value("schema", std::string()) == kSchedulerSchema &&
           value.contains("jobs") && value["jobs"].is_array();
}

// The policy answers with the whole scheduler document on success and with a small refusal
// object on failure.  Storing the refusal would destroy `jobs`, `current`, `view` and the
// counters - and `ValidScheduler` would then reject every call forever, so one refused
// completion would brick the whole pipeline.  A refusal is therefore handed back to the caller
// and the document is left untouched.
Json Absorb(Json* scheduler, Json result) {
    if (IsSchedulerDocument(result)) {
        *scheduler = std::move(result);
        return Json();
    }
    return result;
}

std::string RefusalOf(const Json& refusal, const std::string& fallback) {
    if (refusal.is_object() && refusal.contains("refusal")) {
        return refusal["refusal"].value("message", fallback);
    }
    return fallback;
}

}  // namespace

struct AsyncBridge::Impl {
    Impl(Config in_config, Runner in_runner, Poster in_poster)
        : config(in_config),
          runner(std::move(in_runner)),
          poster(std::move(in_poster)) {
        scheduler = CreateScheduler({{"debounce_ms", config.debounce_ms},
                                     {"interactive_slots", 1},
                                     {"background_slots", 1},
                                     {"queue_cap", config.queue_cap},
                                     {"timeout_ms", config.timeout_ms}});
    }

    // ---- guarded by mutex ---------------------------------------------------- //
    Config config;
    Runner runner;
    Poster poster;
    Json scheduler = Json::object();
    std::map<int, Json> payloads;
    std::map<int, Completion> completions;
    std::map<int, std::shared_ptr<CancellationToken>> tokens;
    std::mutex mutex;
    std::condition_variable wake;
    // Signalled when the worker leaves its loop, so Shutdown can wait a bounded time for a
    // runner that cannot be interrupted.
    std::condition_variable finished;
    bool worker_done = false;

    // ---- atomics: readable without the lock ---------------------------------- //
    std::atomic<bool> stopping{false};
    std::atomic<bool> stalled{false};   // a job the worker cannot preempt is running
    // The job the worker is inside right now.  Reaping it as "timed out" would clear the
    // caller's busy state while the runner is still in a child process, which is exactly how a
    // second child would end up fighting the first for the writer lease.
    std::atomic<int> active{-1};
    std::atomic<int> delivered{0};
    std::atomic<int> dropped_after_close{0};
    std::atomic<int> runner_failures{0};
    std::thread worker;

    Json CountersLocked() const {
        Json counters = scheduler.contains("counters") ? scheduler["counters"] : Json::object();
        counters["delivered"] = delivered.load();
        counters["dropped_after_close"] = dropped_after_close.load();
        counters["runner_failures"] = runner_failures.load();
        counters["busy"] = stalled.load();
        return counters;
    }

    void Deliver(Json decision, Completion on_done) {
        if (!on_done) return;
        if (stopping.load()) {
            ++dropped_after_close;
            return;
        }
        // The poster owns the thread hop.  If it cannot be called (a closed window), the
        // completion is dropped and counted rather than run on the worker.
        try {
            poster([this, decision = std::move(decision), on_done = std::move(on_done)]() {
                if (stopping.load()) {
                    ++dropped_after_close;
                    return;
                }
                ++delivered;
                try {
                    on_done(decision);
                } catch (...) {
                    // A throwing completion must not take the event loop down.
                }
            });
        } catch (...) {
            ++dropped_after_close;
        }
    }

    static const Json* FindJob(const Json& scheduler, int job_id) {
        if (!scheduler.contains("jobs") || !scheduler["jobs"].is_array()) return nullptr;
        for (const auto& job : scheduler["jobs"]) {
            if (job.value("job_id", -1) == job_id) return &job;
        }
        return nullptr;
    }

    static bool IsTerminal(const std::string& state) {
        return state == "cancelled" || state == "superseded" || state == "evicted" ||
               state == "timed_out" || state == "failed" || state == "discarded";
    }

    // A job can leave the queue without ever running: a newer request supersedes it, the
    // queue evicts it, the user cancels it while it is still pending, or its deadline
    // expires before a worker picks it up.  In every one of those cases the caller is still
    // holding a completion - and if it never runs, the editor stays "busy" forever.  So a
    // terminal job that is not the one we just ran is reaped with an explicit decision.
    void ReapTerminal() {
        struct Pending {
            int job_id;
            Completion on_done;
            Json decision;
        };
        std::vector<Pending> ready;
        {
            std::lock_guard<std::mutex> lock(mutex);
            for (auto it = completions.begin(); it != completions.end();) {
                if (it->first == active.load()) {
                    // The runner for this job is still alive; it will report for itself.
                    ++it;
                    continue;
                }
                const Json* job = FindJob(scheduler, it->first);
                const std::string state =
                    job == nullptr ? std::string("cancelled") : job->value("state", std::string());
                if (!IsTerminal(state)) {
                    ++it;
                    continue;
                }
                Json decision = {{"decision", state == "cancelled" ? "cancelled" : "discarded"},
                                 {"published", false},
                                 {"job_id", it->first},
                                 {"reason", job == nullptr
                                                ? std::string("the job left the queue")
                                                : job->value("detail", std::string())}};
                ready.push_back(Pending{it->first, std::move(it->second), std::move(decision)});
                payloads.erase(it->first);
                tokens.erase(it->first);
                it = completions.erase(it);
            }
        }
        for (Pending& item : ready) {
            Deliver(std::move(item.decision), std::move(item.on_done));
        }
    }

    void RunOne(int job_id, Json payload, std::shared_ptr<CancellationToken> token) {
        stalled.store(true);
        Json result;
        try {
            result = runner ? runner(payload, token.get()) : Json::object();
        } catch (const std::exception& error) {
            ++runner_failures;
            result = {{"ok", false},
                      {"error", {{"code", "runner_exception"}, {"message", error.what()}}}};
        } catch (...) {
            ++runner_failures;
            result = {{"ok", false},
                      {"error", {{"code", "runner_exception"},
                                 {"message", "the runner threw an unknown exception"}}}};
        }
        stalled.store(false);

        Completion on_done;
        Json decision;
        {
            std::lock_guard<std::mutex> lock(mutex);
            Json completed = CompleteTask(scheduler, job_id, result, NowMs());
            const Json refusal = Absorb(&scheduler, std::move(completed));
            if (!refusal.is_null()) {
                // The job left the running state underneath us (its deadline expired while the
                // runner was still inside a child process, or it was cancelled).  The queue is
                // intact; the caller still gets a decision, and the reason names the cause.
                decision = {{"decision", "discarded"},
                            {"published", false},
                            {"job_id", job_id},
                            {"reason", RefusalOf(refusal,
                                                 "the job was no longer running when it "
                                                 "finished")}};
            } else {
                decision = DecisionFrom(scheduler,
                                        "the job finished but its result was refused");
            }
            decision["job_id"] = job_id;
            // One shape for every outcome: the caller must be able to ask `published`
            // without also decoding `decision`, and a cancelled or failed job must never
            // look publishable by a missing field.
            const std::string verdict = decision.value("decision", std::string());
            if (!decision.contains("published")) {
                decision["published"] = verdict == "published";
            }
            if (!decision.contains("reason")) {
                decision["reason"] = verdict == "published"
                                         ? std::string()
                                         : (verdict == "cancelled"
                                                ? "the job was cancelled before publication"
                                                : "the job did not publish a result");
            }
            // A failure keeps its diagnostic: "the job did not publish" with no message is not
            // something the user can act on.
            if (!decision.value("published", false) && result.is_object() &&
                result.contains("error") && result["error"].is_object()) {
                const std::string message = result["error"].value("message", std::string());
                const std::string code = result["error"].value("code", std::string());
                if (!message.empty()) {
                    decision["reason"] = message;
                    decision["code"] = code;
                    decision["decision"] = "failed";
                }
            }
            // Only a published result carries the payload: a discarded one must be
            // impossible to apply by accident.
            if (decision.value("published", false)) decision["result"] = std::move(result);
            const auto found = completions.find(job_id);
            if (found != completions.end()) {
                on_done = std::move(found->second);
                completions.erase(found);
            }
            payloads.erase(job_id);
            tokens.erase(job_id);
            active.store(-1);
        }
        Deliver(std::move(decision), std::move(on_done));
    }

    void Loop() {
        for (;;) {
            // Every job the policy marked `running` in this pass must get a runner.  Running
            // only the first one would leave the others `running` with a deadline and no
            // worker: their completion would never fire and they would hold their slot until
            // the deadline reaped them.
            std::vector<int> started_ids;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (stopping.load()) {
                    worker_done = true;
                    finished.notify_all();
                    return;
                }
                const Json refusal = Absorb(&scheduler, StartDueTasks(scheduler, NowMs()));
                if (!refusal.is_null()) {
                    // The queue is intact; the answer is a refusal, so nothing started.
                    wake.wait_for(lock, std::chrono::milliseconds(20));
                    continue;
                }
                const Json started = scheduler.contains("last") &&
                                             scheduler["last"].contains("started")
                                         ? scheduler["last"]["started"]
                                         : Json::array();
                for (const auto& item : started) {
                    if (!item.is_number()) continue;
                    const int candidate = item.get<int>();
                    if (payloads.find(candidate) == payloads.end()) continue;
                    started_ids.push_back(candidate);
                    if (tokens.find(candidate) == tokens.end()) {
                        tokens[candidate] = std::make_shared<CancellationToken>();
                    }
                }
                if (started_ids.empty()) {
                    // Nothing due: sleep until a submit wakes us, or 20 ms, so a debounce
                    // window that elapses with no new submission still starts the job.
                    wake.wait_for(lock, std::chrono::milliseconds(20));
                    continue;
                }
            }
            // Sequentially, in the order the policy chose (priority first): one child process at
            // a time is the whole point of the single worker.
            for (const int job_id : started_ids) {
                Json payload;
                std::shared_ptr<CancellationToken> token;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    const auto payload_found = payloads.find(job_id);
                    if (payload_found == payloads.end()) continue;  // reaped in between
                    payload = payload_found->second;
                    const auto token_found = tokens.find(job_id);
                    if (token_found != tokens.end()) token = token_found->second;
                    active.store(job_id);
                }
                RunOne(job_id, std::move(payload), std::move(token));
            }
        }
    }
};

AsyncBridge::AsyncBridge(Config config, Runner runner, Poster poster)
    : impl_(std::make_unique<Impl>(config, std::move(runner), std::move(poster))) {
    impl_->worker = std::thread([this] { impl_->Loop(); });
}

AsyncBridge::~AsyncBridge() { Shutdown(); }

Json AsyncBridge::SetCurrent(const std::string& project, const Json& identity) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    Json next = identity.is_object() ? identity : Json::object();
    next["project"] = project;
    // Qualified: the member has the same name as the policy function it delegates to.  A
    // refusal (an empty project name, say) must not replace the document.
    const Json refusal = Absorb(&impl_->scheduler, perf::SetCurrent(impl_->scheduler, next));
    if (!refusal.is_null()) return refusal;
    return impl_->scheduler.value("last", Json::object());
}

Json AsyncBridge::Submit(const std::string& kind, const std::string& project,
                         const Json& identity, Json payload, Completion on_done) {
    Json response;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->stopping.load()) {
            return {{"accepted", false}, {"reason", "the bridge is shutting down"}};
        }
        Json task = identity.is_object() ? identity : Json::object();
        task["kind"] = kind;
        task["project"] = project;
        Json submitted = SubmitTask(std::move(impl_->scheduler), task, NowMs());
        // A refusal (backpressure, unknown kind, missing project) must not replace the queue.
        const Json refusal = Absorb(&impl_->scheduler, std::move(submitted));
        if (!refusal.is_null()) {
            return {{"accepted", false},
                    {"reason", RefusalOf(refusal, "the scheduler refused the job")}};
        }
        const Json decision = impl_->scheduler.value("last", Json::object());
        if (decision.value("decision", std::string()) == "duplicate") {
            return {{"accepted", false},
                    {"job_id", decision.value("job_id", -1)},
                    {"reason", "an equivalent job is already queued or running"}};
        }
        const int job_id = decision.value("job_id", -1);
        if (job_id < 0) {
            return {{"accepted", false}, {"reason", "the scheduler did not return a job id"}};
        }
        impl_->payloads[job_id] = std::move(payload);
        impl_->completions[job_id] = std::move(on_done);
        impl_->tokens[job_id] = std::make_shared<CancellationToken>();
        impl_->wake.notify_one();
        response = {{"accepted", true}, {"job_id", job_id}};
    }
    // This submit may have superseded or evicted an older job; its caller must be told.
    impl_->ReapTerminal();
    return response;
}

Json AsyncBridge::Invalidate(const std::string& project, const std::string& reason) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const Json refusal =
        Absorb(&impl_->scheduler, MarkStale(impl_->scheduler, project, reason, NowMs()));
    if (!refusal.is_null()) return refusal;
    return impl_->scheduler.value("last", Json::object());
}

Json AsyncBridge::CancelGeneration(const std::string& project, int max_generation) {
    Json result;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // Cancel the policy first, then the workers: a token set before the policy would let
        // a runner stop for a job the scheduler still considers live.
        const Json refusal = Absorb(&impl_->scheduler,
                                    perf::CancelGeneration(impl_->scheduler, project,
                                                           max_generation, NowMs()));
        if (!refusal.is_null()) return refusal;
        result = impl_->scheduler.value("last", Json::object());
        const Json cancelled = result.value("cancelled_or_cancelling", Json::array());
        for (const auto& item : cancelled) {
            if (!item.is_number()) continue;
            const auto found = impl_->tokens.find(item.get<int>());
            if (found != impl_->tokens.end() && found->second) found->second->Cancel();
        }
        impl_->wake.notify_one();
    }
    // A job cancelled while it was still pending never reaches a worker, so its caller has to
    // be answered here or the UI stays busy forever.
    impl_->ReapTerminal();
    return result;
}

Json AsyncBridge::Tick() {
    Json timed_out;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const Json refusal = Absorb(&impl_->scheduler, TickTasks(impl_->scheduler, NowMs()));
        if (!refusal.is_null()) return Json::array();
        timed_out = impl_->scheduler.value("last", Json::object())
                        .value("timed_out", Json::array());
        for (const auto& item : timed_out) {
            if (!item.is_number()) continue;
            const auto found = impl_->tokens.find(item.get<int>());
            if (found != impl_->tokens.end() && found->second) found->second->Cancel();
        }
    }
    impl_->ReapTerminal();
    return timed_out;
}

Json AsyncBridge::State() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return SchedulerState(impl_->scheduler);
}

Json AsyncBridge::Counters() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->CountersLocked();
}

bool AsyncBridge::Busy() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const Json state = SchedulerState(impl_->scheduler);
    const Json queue = state.value("queue", Json::object());
    return queue.value("pending", 0) > 0 || queue.value("running", 0) > 0 ||
           queue.value("cancelling", 0) > 0 || impl_->stalled.load();
}

void AsyncBridge::Shutdown() {
    if (!impl_) return;
    impl_->stopping.store(true);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // Every token is cancelled so a cooperative runner returns promptly; an
        // uninterruptible one is waited for, because killing a child process mid-write is
        // exactly what the plan forbids.
        for (auto& item : impl_->tokens) {
            if (item.second) item.second->Cancel();
        }
    }
    impl_->wake.notify_all();
    if (impl_->worker.joinable()) {
        bool done = false;
        {
            std::unique_lock<std::mutex> lock(impl_->mutex);
            done = impl_->finished.wait_for(
                lock, std::chrono::milliseconds(impl_->config.shutdown_wait_ms),
                [this] { return impl_->worker_done; });
        }
        if (done) {
            impl_->worker.join();
        } else {
            // A runner is still inside an uninterruptible pass.  Blocking the close would
            // hang the window for as long as the task timeout allows, and freeing the state
            // would let the running thread read freed memory, so the thread is detached and
            // its state is leaked on purpose.  `stopping` keeps it from delivering anything.
            impl_->dropped_after_close += 1;
            impl_->worker.detach();
            (void)impl_.release();
            return;
        }
    }
    std::lock_guard<std::mutex> lock(impl_->mutex);
    // Late completions are dropped and counted; the owning window may already be gone.
    impl_->dropped_after_close += static_cast<int>(impl_->completions.size());
    impl_->completions.clear();
    impl_->payloads.clear();
    impl_->tokens.clear();
}

}  // namespace sigflow::graph_edit::perf
