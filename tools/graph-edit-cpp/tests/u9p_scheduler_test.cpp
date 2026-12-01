// Performance U9.1: the background task scheduler and its publish gate.  The interesting
// failures here are ordering failures, so every check drives the clock by hand.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u9p_scheduler.h"

using sigflow::graph_edit::perf::CancelGeneration;
using sigflow::graph_edit::perf::CancelTask;
using sigflow::graph_edit::perf::CompleteTask;
using sigflow::graph_edit::perf::CreateScheduler;
using sigflow::graph_edit::perf::FailTask;
using sigflow::graph_edit::perf::Json;
using sigflow::graph_edit::perf::MarkStale;
using sigflow::graph_edit::perf::PublishGateDecision;
using sigflow::graph_edit::perf::SchedulerState;
using sigflow::graph_edit::perf::SetCurrent;
using sigflow::graph_edit::perf::StartDueTasks;
using sigflow::graph_edit::perf::SubmitTask;
using sigflow::graph_edit::perf::TaskKinds;
using sigflow::graph_edit::perf::TickTasks;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Scheduler(int debounce = 200, int background_slots = 2, int interactive_slots = 1,
               int queue_cap = 8, int timeout_ms = 1000) {
    return CreateScheduler({{"debounce_ms", debounce},
                            {"background_slots", background_slots},
                            {"interactive_slots", interactive_slots},
                            {"queue_cap", queue_cap},
                            {"timeout_ms", timeout_ms}});
}

Json Current(const std::string& epoch, const std::string& digest, int revision,
             int generation) {
    return {{"project", "p"},
            {"session_epoch", epoch},
            {"snapshot_digest", digest},
            {"draft_revision", revision},
            {"generation", generation}};
}

Json Task(const std::string& kind, int revision, int generation,
          const std::string& project = "p") {
    return {{"kind", kind},
            {"project", project},
            {"session_epoch", "e1"},
            {"snapshot_digest", "d1"},
            {"draft_revision", revision},
            {"generation", generation}};
}

int JobId(const Json& scheduler) { return scheduler["last"].value("job_id", -1); }

std::string JobState(const Json& scheduler, int job_id) {
    for (const auto& job : scheduler["jobs"]) {
        if (job.value("job_id", -1) == job_id) return job.value("state", std::string());
    }
    return "missing";
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the kind table is the policy: interactive first, commit not interruptible.
        {
            const Json kinds = TaskKinds();
            Check(kinds.value("ok", false) && kinds["kinds"].size() == 6,
                  "u9.1/sched: six task kinds are declared", kinds["counts"].dump());
            bool interactive_first = false;
            bool commit_not_cancellable = false;
            bool prefetch_last = false;
            for (const auto& kind : kinds["kinds"]) {
                if (kind.value("kind", std::string()) == "interactive") {
                    interactive_first = kind.value("priority", 99) == 0 &&
                                        kind.value("slot", std::string()) ==
                                            "interactive";
                }
                if (kind.value("kind", std::string()) == "save_commit") {
                    commit_not_cancellable = !kind.value("cancellable", true);
                }
                if (kind.value("kind", std::string()) == "prefetch") {
                    prefetch_last = kind.value("priority", 0) == 4;
                }
            }
            Check(interactive_first, "u9.1/sched: interaction owns the interactive slot");
            Check(commit_not_cancellable,
                  "u9.1/sched: a commit is never torn down once it started");
            Check(prefetch_last, "u9.1/sched: prefetch is the least important kind");
        }

        // (b) an unknown kind and a nameless project are refusals, not silent successes.
        {
            Json scheduler = Scheduler();
            const Json bad_kind = SubmitTask(scheduler, {{"kind", "teleport"},
                                                         {"project", "p"}}, 0);
            Check(!bad_kind.value("ok", true) &&
                      bad_kind["refusal"].value("code", std::string()) ==
                          "scheduler.unknown_kind",
                  "u9.1/sched: an unknown kind is refused",
                  bad_kind.dump().substr(0, 160));
            const Json bad_project =
                SubmitTask(scheduler, {{"kind", "synth"}, {"project", ""}}, 0);
            Check(!bad_project.value("ok", true),
                  "u9.1/sched: a task must name its project");
        }

        // (c) interactive runs immediately; a synth waits out its debounce window.
        {
            Json scheduler = Scheduler();
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("interactive", 1, 1), 0);
            const int interactive_id = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            Check(JobState(scheduler, interactive_id) == "running",
                  "u9.1/sched: an interaction does not wait for a debounce window");

            scheduler = SubmitTask(scheduler, Task("synth", 1, 2), 10);
            const int synth_id = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 20);
            Check(JobState(scheduler, synth_id) == "pending",
                  "u9.1/sched: a synthesis is still inside its debounce window",
                  JobState(scheduler, synth_id));
            scheduler = StartDueTasks(scheduler, 210);
            Check(JobState(scheduler, synth_id) == "running",
                  "u9.1/sched: it starts once the window has elapsed", scheduler["last"].dump());
        }

        // (d) the gate publishes a result only while all four bindings still match.
        {
            Json scheduler = Scheduler();
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("interactive", 1, 1), 0);
            const int job_id = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = CompleteTask(scheduler, job_id, {{"ok", true}, {"revision", 2}}, 5);
            Check(scheduler["last"].value("decision", std::string()) == "published",
                  "u9.1/sched: a matching result is published", scheduler["last"].dump());
            const Json state = SchedulerState(scheduler);
            const Json& project = state["projects"][0];
            Check(project.value("published_revision", -1) == 2 &&
                      project.value("status", std::string()) == "ready",
                  "u9.1/sched: the published revision is the one the job produced",
                  project.dump());
        }

        // (e) a result for an older generation is discarded, and the shown graph is kept
        // and marked - never replaced, never silently presented as current.
        {
            Json scheduler = Scheduler();
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("interactive", 1, 1), 0);
            const int first = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = CompleteTask(scheduler, first, {{"ok", true}, {"revision", 2}}, 5);

            // The user typed again while a second job was in flight.
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 2, 2));
            scheduler = SubmitTask(scheduler, Task("synth", 2, 2), 10);
            const int second = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 400);
            Check(JobState(scheduler, second) == "running",
                  "u9.1/sched: the second job started");
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 3, 3));
            scheduler = CompleteTask(scheduler, second, {{"ok", true}, {"revision", 2}}, 500);

            Check(scheduler["last"].value("decision", std::string()) == "discarded",
                  "u9.1/sched: a result for an older revision is discarded",
                  scheduler["last"].dump());
            Check(scheduler["last"].value("published", true) == false,
                  "u9.1/sched: a discarded result publishes nothing");
            const std::string reason = scheduler["last"].value("reason", std::string());
            Check(reason.find("draft revision moved") != std::string::npos,
                  "u9.1/sched: the reason names the binding that moved", reason);
            Check(scheduler["last"]["gates"]["generation"].value("match", true) == false,
                  "u9.1/sched: the gate reports the generation mismatch");
            const Json state = SchedulerState(scheduler);
            Check(state["projects"][0].value("published_revision", -1) == 2,
                  "u9.1/sched: the last good revision is still the published one",
                  state["projects"][0].dump());
            Check(state["projects"][0].value("stale", false),
                  "u9.1/sched: the project is marked stale after a discard");
            Check(state["counters"].value("discarded_stale", 0) == 1,
                  "u9.1/sched: the discard is counted");
        }

        // (f) the gate as a standalone question: each binding is named.
        {
            const Json job = Task("synth", 4, 9);
            const Json match = PublishGateDecision(
                {{"session_epoch", "e1"}, {"snapshot_digest", "d1"},
                 {"draft_revision", 4}, {"generation", 9}}, job);
            Check(match.value("accept", false),
                  "u9.1/sched: the gate accepts an exact match");
            const Json digest = PublishGateDecision(
                {{"session_epoch", "e1"}, {"snapshot_digest", "d2"},
                 {"draft_revision", 4}, {"generation", 9}}, job);
            Check(!digest.value("accept", true) &&
                      digest["reason"].get<std::string>().find("snapshot/config digest") !=
                          std::string::npos,
                  "u9.1/sched: a different snapshot digest is refused by name",
                  digest["reason"].dump());
        }

        // (g) a duplicate is not a second job, and a newer generation supersedes a pending
        // one instead of leaving both to run.
        {
            Json scheduler = Scheduler(200, 0);  // no background slot: jobs stay pending
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("prefetch", 1, 1), 0);
            const int first = JobId(scheduler);
            scheduler = SubmitTask(scheduler, Task("prefetch", 1, 1), 10);
            Check(scheduler["last"].value("decision", std::string()) == "duplicate",
                  "u9.1/sched: the same request is not queued twice");
            Check(scheduler["jobs"].size() == 1, "u9.1/sched: the queue still holds one job",
                  std::to_string(scheduler["jobs"].size()));
            scheduler = SubmitTask(scheduler, Task("prefetch", 2, 2), 20);
            Check(scheduler["counters"].value("superseded", 0) == 1,
                  "u9.1/sched: the older pending job is superseded",
                  scheduler["counters"].dump());
            Check(JobState(scheduler, first) == "superseded",
                  "u9.1/sched: the superseded job is named as such");
        }

        // (g2) a tag separates two different questions of the same kind, so a hover query for
        // one pin does not refuse the query for the next one.
        {
            Json scheduler = Scheduler(200, 0);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            Json tagged = Task("prefetch", 1, 1);
            tagged["tag"] = "pin:a";
            scheduler = SubmitTask(scheduler, tagged, 0);
            const int first = JobId(scheduler);
            Json other = Task("prefetch", 1, 1);
            other["tag"] = "pin:b";
            scheduler = SubmitTask(scheduler, other, 0);
            Check(scheduler.value("last", Json::object()).value("decision", std::string()) ==
                      "accepted",
                  "u9.1/sched: a different tag is a different request",
                  scheduler["last"].dump());
            Check(scheduler["jobs"].size() == 2,
                  "u9.1/sched: both tagged jobs are queued",
                  std::to_string(scheduler["jobs"].size()));
            scheduler = SubmitTask(scheduler, tagged, 10);
            Check(scheduler.value("last", Json::object()).value("decision", std::string()) ==
                      "duplicate",
                  "u9.1/sched: the same tag is still a duplicate");
            (void)first;
        }

        // (h) a running job is left alone when a newer generation arrives: the gate will
        // discard its result, and tearing down work mid-flight is not the scheduler's job.
        {
            Json scheduler = Scheduler(0, 2);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("synth", 1, 1), 0);
            const int first = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = SubmitTask(scheduler, Task("synth", 2, 2), 10);
            Check(JobState(scheduler, first) == "running",
                  "u9.1/sched: a newer request does not interrupt a running build");
            Check(scheduler["jobs"].size() == 2,
                  "u9.1/sched: the newer request is queued behind it");
        }

        // (i) backpressure: a prefetch is sacrificeable, an interaction is not.
        {
            // The queue is full of jobs that are *more* important than the one refused, so
            // nothing may be displaced.
            Json scheduler = Scheduler(200, 0, 1, 2);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("synth", 1, 1), 0);
            scheduler = SubmitTask(scheduler, Task("synth", 2, 2, "q"), 0);
            Json refused = SubmitTask(scheduler, Task("prefetch", 1, 1), 0);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", std::string()) ==
                          "scheduler.backpressure",
                  "u9.1/sched: a full queue refuses a job it cannot displace",
                  refused.dump().substr(0, 240));

            Json tight = Scheduler(200, 0, 1, 2);
            tight = SetCurrent(tight, Current("e1", "d1", 1, 1));
            tight = SubmitTask(tight, Task("prefetch", 1, 1), 0);
            tight = SubmitTask(tight, Task("prefetch", 1, 1, "q"), 0);
            tight = SubmitTask(tight, Task("interactive", 1, 2), 0);
            Check(tight.value("ok", false),
                  "u9.1/sched: an interaction evicts a prefetch to make room",
                  tight.value("ok", false) ? tight["last"].dump()
                                           : tight.dump().substr(0, 240));
            Check(tight["counters"].value("evicted", 0) == 1,
                  "u9.1/sched: the eviction is counted", tight["counters"].dump());
        }

        // (j) a commit in flight cannot be cancelled; a queued job can.
        {
            Json scheduler = Scheduler(0, 2);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("save_commit", 1, 1), 0);
            const int commit = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            const Json refused = CancelTask(scheduler, commit, "user pressed Esc", 5);
            Check(!refused.value("ok", true) &&
                      refused["refusal"].value("code", std::string()) ==
                          "scheduler.not_cancellable",
                  "u9.1/sched: a running commit refuses cancellation",
                  refused.dump().substr(0, 200));

            Json second = Scheduler(200, 0);
            second = SetCurrent(second, Current("e1", "d1", 1, 1));
            second = SubmitTask(second, Task("synth", 1, 1), 0);
            const int queued = JobId(second);
            second = CancelTask(second, queued, "", 5);
            Check(JobState(second, queued) == "cancelled" &&
                      second["last"].value("decision", std::string()) == "dropped",
                  "u9.1/sched: a queued job is dropped at once");
        }

        // (k) a cancel request on a cancellable running job, then its worker reports back.
        {
            Json scheduler = Scheduler(0, 2);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("synth", 1, 1), 0);
            const int job_id = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = CancelTask(scheduler, job_id, "user typed again", 5);
            Check(JobState(scheduler, job_id) == "cancelling",
                  "u9.1/sched: a cancellable job enters cancelling, not cancelled");
            // The worker ignores its own success: a cancelled job publishes nothing.
            scheduler = CompleteTask(scheduler, job_id, {{"ok", true}, {"revision", 1}}, 9);
            Check(scheduler["last"].value("decision", std::string()) == "cancelled",
                  "u9.1/sched: a cancelled job publishes nothing even when it succeeded",
                  scheduler["last"].dump());
            Check(SchedulerState(scheduler)["projects"][0].value("published", false) ==
                      false,
                  "u9.1/sched: nothing was published for the cancelled job");
        }

        // (l) a generation sweep only reaches the jobs it was meant for.
        {
            Json scheduler = Scheduler(200, 0);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("synth", 1, 5), 0);
            const int old_job = JobId(scheduler);
            scheduler = SubmitTask(scheduler, Task("synth", 1, 7, "q"), 0);
            const int new_job = JobId(scheduler);
            scheduler = CancelGeneration(scheduler, "p", 5, 10);
            Check(JobState(scheduler, old_job) == "cancelled",
                  "u9.1/sched: the sweep cancels the job it was asked about");
            Check(JobState(scheduler, new_job) == "pending",
                  "u9.1/sched: a job of another project is untouched");
        }

        // (m) failure and timeout keep the last good result and say why.
        {
            Json scheduler = Scheduler(0, 2, 1, 8, 100);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("interactive", 1, 1), 0);
            const int first = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = CompleteTask(scheduler, first, {{"ok", true}, {"revision", 1}}, 5);

            scheduler = SubmitTask(scheduler, Task("synth", 1, 2), 10);
            const int failing = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 300);
            scheduler = FailTask(scheduler, failing,
                                 {{"code", "parse_error"}, {"message", "unexpected end"}},
                                 400);
            Json state = SchedulerState(scheduler);
            Check(state["projects"][0].value("published_revision", -1) == 1,
                  "u9.1/sched: a failure keeps the last published revision",
                  state["projects"][0].dump());
            Check(state["projects"][0].value("stale_reason", std::string()) ==
                      "unexpected end",
                  "u9.1/sched: the failure reason is visible");

            scheduler = SubmitTask(scheduler, Task("prefetch", 1, 3), 500);
            const int slow = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 700);
            scheduler = TickTasks(scheduler, 2000);
            state = SchedulerState(scheduler);
            Check(JobState(scheduler, slow) == "timed_out",
                  "u9.1/sched: a job past its deadline is timed out");
            Check(state["counters"].value("timed_out", 0) == 1,
                  "u9.1/sched: the timeout is counted");
        }

        // (n) external invalidation marks the project without touching the graph.
        {
            Json scheduler = Scheduler();
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = MarkStale(scheduler, "p", "the file changed on disk", 10);
            const Json state = SchedulerState(scheduler);
            Check(state["projects"][0].value("stale", false),
                  "u9.1/sched: an external change marks the view stale");
            Check(state["projects"][0].value("status", std::string()) == "error",
                  "u9.1/sched: with nothing published the status is error, not ready",
                  state["projects"][0].dump());
        }

        // (o) a draft that moves past the published revision shows 'updating', not 'ready'.
        {
            Json scheduler = Scheduler();
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 1, 1));
            scheduler = SubmitTask(scheduler, Task("interactive", 1, 1), 0);
            const int job_id = JobId(scheduler);
            scheduler = StartDueTasks(scheduler, 0);
            scheduler = CompleteTask(scheduler, job_id, {{"ok", true}, {"revision", 1}}, 5);
            scheduler = SetCurrent(scheduler, Current("e1", "d1", 2, 2));
            const Json state = SchedulerState(scheduler);
            Check(state["projects"][0].value("status", std::string()) == "stale",
                  "u9.1/sched: a moved draft leaves the shown graph marked stale",
                  state["projects"][0].dump());
            Check(state["projects"][0].value("current_revision", -1) == 2 &&
                      state["projects"][0].value("published_revision", -1) == 1,
                  "u9.1/sched: the two revisions are reported separately");
        }
    } catch (const std::exception& error) {
        std::printf("FAIL u9.1/sched: unexpected exception: %s\n", error.what());
        ++g_failures;
    }

    std::printf("SUMMARY u9.1-scheduler: %s\n",
                g_failures == 0 ? "all checks passed" : "failures");
    return g_failures == 0 ? 0 : 1;
}
