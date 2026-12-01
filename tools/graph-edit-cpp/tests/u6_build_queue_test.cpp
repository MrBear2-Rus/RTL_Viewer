// U6.2: the build queue.  Debounced, one build at a time, cancellable, with a publish gate
// that keeps an older result from replacing a newer graph, and a failed build that keeps
// the last good graph and says it is stale.
#include <cstdio>
#include <string>

#include "graph_edit/u6_build_queue.h"

using sigflow::graph_edit::BuildQueueState;
using sigflow::graph_edit::CancelBuild;
using sigflow::graph_edit::CompleteBuild;
using sigflow::graph_edit::CreateBuildQueue;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::StartDueBuild;
using sigflow::graph_edit::SubmitBuild;
using sigflow::graph_edit::TickBuildQueue;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json GraphOf(const std::string& tag) { return {{"tag", tag}}; }

int RunningJob(const Json& queue) {
    if (!queue.contains("running") || queue["running"].is_null()) return -1;
    return queue["running"].value("job_id", -1);
}

}  // namespace

int main() {
    try {
        // (a) submit, debounce, start.
        {
            Json queue = CreateBuildQueue(250, 60000);
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            Check(queue["pending"].is_object(), "u6.2/queue: a submission becomes pending");
            Json early = StartDueBuild(queue, 100);
            Check(early["running"].is_null(),
                  "u6.2/queue: nothing starts inside the debounce window");
            Json started = StartDueBuild(queue, 300);
            Check(RunningJob(started) >= 0, "u6.2/queue: the build starts after the window");
            Check(started["pending"].is_null(),
                  "u6.2/queue: starting clears the pending request");
        }
        // (b) a second submission inside the window replaces the first.
        {
            Json queue = CreateBuildQueue(250, 60000);
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = SubmitBuild(queue, 2, "snap-2", 50);
            Check(queue["counts"].value("coalesced", 0) == 1,
                  "u6.2/queue: the replaced submission is counted",
                  queue["counts"].dump());
            Check(queue["pending"].value("revision", -1) == 2,
                  "u6.2/queue: the newer revision is the one kept");
            bool noted = false;
            for (const auto& event : queue["events"]) {
                if (event.value("kind", "") == "coalesced") noted = true;
            }
            Check(noted, "u6.2/queue: the coalesce is also an event, not a silent drop");
            // The debounce is measured from the newer submission.
            Json started = StartDueBuild(queue, 200);
            Check(started["running"].is_null(),
                  "u6.2/queue: typing again restarts the debounce window");
            started = StartDueBuild(queue, 320);
            Check(RunningJob(started) >= 0 &&
                      started["running"].value("revision", -1) == 2,
                  "u6.2/queue: the newer revision is the one that builds");
        }
        // (c) a successful build publishes and clears stale.
        {
            Json queue = CreateBuildQueue();
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1000);
            const int job = RunningJob(queue);
            queue = CompleteBuild(queue, job, true, 1100, GraphOf("g1"));
            const Json state = BuildQueueState(queue);
            Check(!state.value("stale", true), "u6.2/queue: a good build clears stale");
            Check(state.value("published_revision", -1) == 1,
                  "u6.2/queue: the published revision is reported");
            Check(state["graph"].value("tag", "") == "g1",
                  "u6.2/queue: the published graph is the built one");
            Check(!state.value("building", true), "u6.2/queue: nothing is building after it");
        }
        // (d) the publish gate: an older build finishing later is discarded.
        {
            Json queue = CreateBuildQueue();
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1000);
            const int old_job = RunningJob(queue);
            // The user keeps typing: revision 2 is requested while revision 1 builds.
            queue = SubmitBuild(queue, 2, "snap-2", 1050);
            queue = CompleteBuild(queue, old_job, true, 1100, GraphOf("g1"));
            Check(queue["counts"].value("discarded", 0) == 1,
                  "u6.2/queue: the old result is discarded, not published",
                  queue["counts"].dump());
            Check(queue["published"].is_null(),
                  "u6.2/queue: nothing was published for the stale revision");
            bool explained = false;
            for (const auto& event : queue["events"]) {
                if (event.value("kind", "") == "discarded" &&
                    event.value("message", "").find("was not published") !=
                        std::string::npos) {
                    explained = true;
                }
            }
            Check(explained, "u6.2/queue: the discard says why");
            // The newer revision then publishes normally.
            queue = StartDueBuild(queue, 1400);
            const int new_job = RunningJob(queue);
            queue = CompleteBuild(queue, new_job, true, 1500, GraphOf("g2"));
            Check(BuildQueueState(queue)["graph"].value("tag", "") == "g2",
                  "u6.2/queue: the current revision is the one published");
        }
        // (e) a failed build keeps the last good graph and marks it stale.
        {
            Json queue = CreateBuildQueue();
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1000);
            queue = CompleteBuild(queue, RunningJob(queue), true, 1100, GraphOf("good"));
            queue = SubmitBuild(queue, 2, "snap-2", 1200);
            queue = StartDueBuild(queue, 1500);
            queue = CompleteBuild(queue, RunningJob(queue), false, 1600, Json(),
                                  "syntax error at line 3");
            const Json state = BuildQueueState(queue);
            Check(state.value("stale", false), "u6.2/queue: a failure marks the view stale");
            Check(state["graph"].value("tag", "") == "good",
                  "u6.2/queue: the last good graph is still published");
            Check(state.value("stale_reason", "").find("syntax error") != std::string::npos,
                  "u6.2/queue: the reason is the build error",
                  state.value("stale_reason", ""));
            Check(state.value("published_revision", -1) == 1,
                  "u6.2/queue: the published revision stays the last good one");
        }
        // (f) cancel leaves the published graph in place, still stale.
        {
            Json queue = CreateBuildQueue();
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1000);
            queue = CompleteBuild(queue, RunningJob(queue), true, 1100, GraphOf("g1"));
            queue = SubmitBuild(queue, 2, "snap-2", 1200);
            queue = StartDueBuild(queue, 1500);
            const int job = RunningJob(queue);
            queue = CancelBuild(queue, job, 1600);
            Check(queue["counts"].value("cancelled", 0) == 1,
                  "u6.2/queue: the cancel is counted");
            Check(queue["running"].is_null(), "u6.2/queue: nothing is running after cancel");
            Check(BuildQueueState(queue).value("stale", false),
                  "u6.2/queue: a cancelled build leaves the view stale");
            // A late result for a cancelled job is refused by job id.
            Check(!CompleteBuild(queue, job, true, 1700, GraphOf("late")).value("ok", true),
                  "u6.2/queue: a late result for a cancelled job is refused");
        }
        // (g) timeout.
        {
            Json queue = CreateBuildQueue(250, 1000);
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 300);
            const int job = RunningJob(queue);
            // The deadline is start(300) + timeout(1000) = 1300; tick past it.
            queue = TickBuildQueue(queue, 1350);
            Check(queue["running"].is_null(), "u6.2/queue: the timed-out build stops");
            Check(queue["counts"].value("timed_out", 0) == 1,
                  "u6.2/queue: the timeout is counted");
            Check(BuildQueueState(queue).value("stale_reason", "").find("timed out") !=
                      std::string::npos,
                  "u6.2/queue: the reason says it timed out");
            Check(!CompleteBuild(queue, job, true, 1400, GraphOf("late")).value("ok", true),
                  "u6.2/queue: a result after the timeout is refused");
        }
        // (h) refusals.
        {
            Json queue = CreateBuildQueue();
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1000);
            Check(!SubmitBuild(queue, 1, "snap-1", 1100).value("ok", true),
                  "u6.2/queue: submitting a revision that is already building is refused");
            queue = CompleteBuild(queue, RunningJob(queue), true, 1200, GraphOf("g1"));
            Check(!SubmitBuild(queue, 1, "snap-1", 1300).value("ok", true),
                  "u6.2/queue: submitting an already published revision is refused");
            Check(!CompleteBuild(queue, 999, true, 1400, GraphOf("x")).value("ok", true),
                  "u6.2/queue: completing an unknown job is refused");
        }
        // (i) the queue never runs two builds at once.
        {
            Json queue = CreateBuildQueue(0, 60000);
            queue = SubmitBuild(queue, 1, "snap-1", 0);
            queue = StartDueBuild(queue, 1);
            queue = SubmitBuild(queue, 2, "snap-2", 2);
            const Json again = StartDueBuild(queue, 3);
            Check(again["running"].value("revision", -1) == 1,
                  "u6.2/queue: the running build keeps its revision while another waits",
                  again["running"].dump());
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u6_build_queue_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u6_build_queue_test passed\n");
    return 0;
}
