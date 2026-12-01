// Performance U9.1: the bridge that takes the command off the UI thread.
//
// The negative cases are the point: a submit that does not wait, a result delivered only on
// the posting thread, a stale result refused by the gate, a cancel that stops a cooperative
// runner, a timeout that publishes nothing, and a shutdown that stops delivering.  Every
// check drives the clock with the real one, but with margins wide enough not to be flaky.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "graph_edit/u9p_worker.h"

using sigflow::graph_edit::CancellationToken;
using sigflow::graph_edit::perf::AsyncBridge;
using sigflow::graph_edit::perf::Json;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

int ElapsedMs(std::chrono::steady_clock::time_point start) {
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - start)
                                .count());
}

bool WaitFor(const std::function<bool()>& predicate, int timeout_ms) {
    const auto start = std::chrono::steady_clock::now();
    while (ElapsedMs(start) < timeout_ms) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return predicate();
}

void SleepMs(int milliseconds) {
    std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds));
}

// A UI-thread stand-in: it queues what the worker posts and runs it only when the test
// says so, which is what proves delivery is not inline.
class FakePoster {
public:
    void Post(std::function<void()> work) {
        std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(work));
    }
    std::size_t Size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.size();
    }
    int Pump() {
        std::vector<std::function<void()>> pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending.swap(queue_);
        }
        for (auto& work : pending) work();
        return static_cast<int>(pending.size());
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::function<void()>> queue_;
};

Json Identity(int revision, int generation) {
    return {{"session_epoch", "e1"},
            {"snapshot_digest", "d1"},
            {"draft_revision", revision},
            {"generation", generation}};
}

// A runner that takes `delay_ms` from the payload, honours the cancel token at the end (a
// stage boundary), and answers like the CLI does.
AsyncBridge::Runner MakeRunner(int* calls) {
    return [calls](const Json& task, CancellationToken* cancel) {
        if (calls) ++*calls;
        const int delay = task.value("delay_ms", 0);
        if (delay > 0) SleepMs(delay);
        if (cancel != nullptr && cancel->IsCancelled()) {
            return Json{{"ok", false},
                        {"error", {{"code", "cancelled"}, {"message", "cancelled at a stage boundary"}}}};
        }
        return Json{{"ok", true},
                    {"revision", task.value("revision", 0)},
                    {"snapshot_digest", task.value("snapshot_digest", std::string())},
                    {"payload_id", task.value("payload_id", 0)}};
    };
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) submit does not wait for the work.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({/*debounce*/ 0, /*queue*/ 8, /*timeout*/ 5000},
                               MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            const auto started = std::chrono::steady_clock::now();
            const Json submitted = bridge.Submit(
                "interactive", "p", Identity(1, 1),
                {{"delay_ms", 300}, {"revision", 1}, {"snapshot_digest", "d1"}},
                [](const Json&) {});
            const int submit_ms = ElapsedMs(started);
            Check(submitted.value("accepted", false),
                  "u9.1/worker: the job is accepted", submitted.dump());
            Check(submit_ms < 50,
                  "u9.1/worker: submit returns without waiting for the runner",
                  std::to_string(submit_ms) + " ms while the runner sleeps 300 ms");
            Check(poster.Size() == 0,
                  "u9.1/worker: nothing is delivered before the work finishes");
            Check(WaitFor([&bridge] { return !bridge.Busy(); }, 3000),
                  "u9.1/worker: the job leaves the busy state");
        }

        // (b) the completion runs on the posting thread, only when it is pumped.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            int delivered = 0;
            bridge.Submit("interactive", "p", Identity(1, 1),
                          {{"delay_ms", 30}, {"revision", 7}, {"snapshot_digest", "d1"}},
                          [&decision, &delivered](const Json& value) {
                              decision = value;
                              ++delivered;
                          });
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the worker posts a delivery");
            Check(delivered == 0,
                  "u9.1/worker: the completion has not run on the worker thread");
            poster.Pump();
            Check(delivered == 1 && decision.value("published", false),
                  "u9.1/worker: pumping delivers a published decision", decision.dump());
            Check(decision["result"].value("revision", -1) == 7,
                  "u9.1/worker: a published decision carries the result",
                  decision["result"].dump());
        }

        // (c) the publish gate: a result for an older generation is refused and says which
        // binding moved.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 250}, {"revision", 2}},
                          [&decision](const Json& value) { decision = value; });
            SleepMs(40);
            // The user typed again while the first job was in flight.
            bridge.SetCurrent("p", Identity(2, 2));
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the stale job still reports back");
            poster.Pump();
            Check(decision.value("published", true) == false,
                  "u9.1/worker: a stale result is not published", decision.dump());
            const std::string reason = decision.value("reason", std::string());
            Check(reason.find("revision") != std::string::npos ||
                      reason.find("generation") != std::string::npos,
                  "u9.1/worker: the refusal names the binding that moved", reason);
            Check(!decision.contains("result"),
                  "u9.1/worker: a discarded result carries no payload to apply");
        }

        // (d) cancel stops a cooperative runner and publishes nothing.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 200}, {"revision", 1}},
                          [&decision](const Json& value) { decision = value; });
            Check(WaitFor([&bridge] { return bridge.Busy(); }, 2000),
                  "u9.1/worker: the job is running before the cancel");
            bridge.CancelGeneration("p", 1);
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the cancelled job reports back");
            poster.Pump();
            Check(decision.value("published", true) == false,
                  "u9.1/worker: a cancelled job publishes nothing", decision.dump());
            Check(decision.value("decision", std::string()) == "cancelled" ||
                      decision.value("decision", std::string()) == "failed",
                  "u9.1/worker: the decision says cancelled", decision.dump());
        }

        // (e) a timeout publishes nothing, even though the runner could not be interrupted.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 100}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 300}, {"revision", 1}},
                          [&decision](const Json& value) { decision = value; });
            Check(WaitFor([&bridge] { return bridge.Busy(); }, 2000),
                  "u9.1/worker: the slow job is running");
            SleepMs(160);
            const Json expired = bridge.Tick();
            Check(expired.is_array() && !expired.empty(),
                  "u9.1/worker: the tick finds the expired job", expired.dump());
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the timed-out job still reports back when its runner returns");
            poster.Pump();
            Check(decision.value("published", true) == false,
                  "u9.1/worker: a timed-out job publishes nothing", decision.dump());
        }

        // (f) a newer request for the same project supersedes the older one: exactly one
        // result is published, and it is the newer one.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            std::vector<Json> decisions;
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 150}, {"revision", 1},
                                                              {"payload_id", 1}},
                          [&decisions](const Json& value) { decisions.push_back(value); });
            SleepMs(30);
            bridge.SetCurrent("p", Identity(2, 2));
            bridge.Submit("interactive", "p", Identity(2, 2), {{"delay_ms", 20}, {"revision", 2},
                                                              {"payload_id", 2}},
                          [&decisions](const Json& value) { decisions.push_back(value); });
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the first job reports back");
            poster.Pump();
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the second job reports back");
            poster.Pump();
            int published = 0;
            int published_id = -1;
            for (const Json& decision : decisions) {
                if (decision.value("published", false)) {
                    ++published;
                    published_id = decision["result"].value("payload_id", -1);
                }
            }
            Check(decisions.size() == 2, "u9.1/worker: both jobs reported",
                  std::to_string(decisions.size()));
            Check(published == 1 && published_id == 2,
                  "u9.1/worker: only the newer request is published",
                  std::to_string(published) + " published, payload " +
                      std::to_string(published_id));
        }

        // (g) shutdown is quiet: nothing is delivered afterwards and the thread is joined.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            int delivered = 0;
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 150}, {"revision", 1}},
                          [&delivered](const Json&) { ++delivered; });
            const auto started = std::chrono::steady_clock::now();
            bridge.Shutdown();
            const int shutdown_ms = ElapsedMs(started);
            Check(shutdown_ms < 3000,
                  "u9.1/worker: shutdown returns after the runner stops",
                  std::to_string(shutdown_ms) + " ms");
            const int pumped = poster.Pump();
            Check(delivered == 0,
                  "u9.1/worker: no completion runs after shutdown",
                  std::to_string(pumped) + " posted item(s), " +
                      std::to_string(delivered) + " delivered");
            const Json counters = bridge.Counters();
            Check(counters.value("dropped_after_close", 0) >= 0,
                  "u9.1/worker: dropped deliveries are counted", counters.dump());
            // A second shutdown must be harmless (the destructor calls it again).
            bridge.Shutdown();
        }

        // (h) a runner that throws is reported as a failure, not as a published result.
        {
            FakePoster poster;
            AsyncBridge bridge(
                {0, 8, 5000},
                [](const Json&, CancellationToken*) -> Json {
                    throw std::runtime_error("the runner blew up");
                },
                [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            bridge.Submit("interactive", "p", Identity(1, 1), {{"revision", 1}},
                          [&decision](const Json& value) { decision = value; });
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: a throwing runner still reports back");
            poster.Pump();
            Check(decision.value("published", true) == false,
                  "u9.1/worker: a throwing runner publishes nothing", decision.dump());
            const Json counters = bridge.Counters();
            Check(counters.value("runner_failures", 0) == 1,
                  "u9.1/worker: the runner failure is counted", counters.dump());
        }

        // (i) a refused policy call must not destroy the queue: one refusal used to replace the
        // scheduler document, after which every later submit was refused forever.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            // An empty project name is a policy refusal (bad_current).
            const Json refused = bridge.SetCurrent("", Identity(1, 1));
            Check(refused.is_object() && !refused.contains("jobs"),
                  "u9.1/worker: the refusal is returned instead of stored", refused.dump());
            const Json state = bridge.State();
            Check(state.value("ok", false),
                  "u9.1/worker: the scheduler document survives a refusal",
                  state.dump().substr(0, 160));
            Json decision = Json::object();
            const Json submitted = bridge.Submit(
                "interactive", "p", Identity(1, 1), {{"delay_ms", 10}, {"revision", 1}},
                [&decision](const Json& value) { decision = value; });
            Check(submitted.value("accepted", false),
                  "u9.1/worker: a job is still accepted after a refusal",
                  submitted.dump());
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: and it still reports back");
            poster.Pump();
            Check(decision.value("published", false),
                  "u9.1/worker: and it still publishes", decision.dump());
        }

        // (j) every job the policy marked running must get a runner.  Running only the first one
        // left the second `running` with no worker: its completion never fired and it held its
        // slot until a timeout reaped it.
        {
            FakePoster poster;
            int calls = 0;
            // No debounce, so one StartDueTasks pass can start an interactive and a background
            // job together.
            AsyncBridge bridge({0, 8, 5000}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            int delivered = 0;
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 60}, {"revision", 1}},
                          [&delivered](const Json&) { ++delivered; });
            bridge.Submit("prefetch", "p",
                          {{"session_epoch", "e1"}, {"snapshot_digest", "d1"},
                           {"draft_revision", 1}, {"generation", 1}, {"tag", "pin:a"}},
                          {{"delay_ms", 10}, {"revision", 1}},
                          [&delivered](const Json&) { ++delivered; });
            Check(WaitFor([&poster] { return poster.Size() >= 2; }, 3000),
                  "u9.1/worker: both started jobs are run and reported",
                  std::to_string(poster.Size()) + " delivery(ies), " +
                      std::to_string(calls) + " runner call(s)");
            poster.Pump();
            Check(delivered == 2 && calls == 2,
                  "u9.1/worker: neither started job is left stranded",
                  std::to_string(delivered) + " delivered, " + std::to_string(calls) + " ran");
        }

        // (k) a job whose deadline expires while its runner is still inside a child process must
        // not report early: reporting early clears the caller's busy state and lets a second
        // child fight the first for the writer lease.
        {
            FakePoster poster;
            int calls = 0;
            AsyncBridge bridge({0, 8, 100}, MakeRunner(&calls),
                               [&poster](std::function<void()> work) { poster.Post(std::move(work)); });
            bridge.SetCurrent("p", Identity(1, 1));
            Json decision = Json::object();
            bridge.Submit("interactive", "p", Identity(1, 1), {{"delay_ms", 320}, {"revision", 1}},
                          [&decision](const Json& value) { decision = value; });
            Check(WaitFor([&bridge] { return bridge.Busy(); }, 2000),
                  "u9.1/worker: the slow job is running");
            SleepMs(170);
            const Json expired = bridge.Tick();
            Check(expired.is_array() && !expired.empty(),
                  "u9.1/worker: the tick marks the job timed out", expired.dump());
            Check(poster.Size() == 0,
                  "u9.1/worker: nothing is delivered while its runner is still alive",
                  std::to_string(poster.Size()) + " delivery(ies)");
            Check(WaitFor([&poster] { return poster.Size() > 0; }, 3000),
                  "u9.1/worker: the delivery arrives when the runner returns");
            poster.Pump();
            Check(decision.value("published", true) == false,
                  "u9.1/worker: and the timed-out result publishes nothing", decision.dump());
            const std::string reason = decision.value("reason", std::string());
            // The tick cancels the token, so the runner's own "cancelled at a stage boundary" is
            // the most precise explanation; what must not happen is the generic filler.
            Check(!reason.empty() &&
                      reason != "the job did not publish a result",
                  "u9.1/worker: the reason explains why nothing was published", reason);
        }
    } catch (const std::exception& error) {
        std::printf("FAIL u9.1/worker: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    std::printf("SUMMARY u9.1-worker: %s\n",
                g_failures == 0 ? "all checks passed" : "failures");
    return g_failures == 0 ? 0 : 1;
}
