#include "graph_edit/u9p_scheduler.h"

#include <algorithm>
#include <cstddef>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "graph_edit/u9p_config.h"

namespace sigflow::graph_edit::perf {
namespace {

struct KindSpec {
    int priority = 9;
    bool cancellable = true;
    bool serialise = false;
    bool background = true;
    bool debounce = true;
};

const std::map<std::string, KindSpec>& KindTable() {
    static const std::map<std::string, KindSpec> table = {
        // An interaction is the user's own action: it runs now, it owns the project's
        // draft, and it is the only kind that may take the interactive slot.
        {"interactive", KindSpec{0, true, true, false, false}},
        // A draft write is never torn down once it started: half a write is worse than a
        // late one, and the transaction layer, not the scheduler, owns its atomicity.
        {"draft_write", KindSpec{1, false, true, true, false}},
        // A commit follows the same rule for a stronger reason: once it enters its
        // irreversible stage the only honest outcomes are "finished" and "recovered".
        {"save_commit", KindSpec{1, false, true, true, false}},
        {"synth", KindSpec{2, true, false, true, true}},
        {"proof", KindSpec{3, true, false, true, true}},
        {"prefetch", KindSpec{4, true, false, true, true}},
    };
    return table;
}

KindSpec SpecOf(const std::string& kind) {
    const auto found = KindTable().find(kind);
    return found == KindTable().end() ? KindSpec{} : found->second;
}

bool IsKnownKind(const std::string& kind) { return KindTable().count(kind) != 0; }

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kSchedulerSchema},
            {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

bool ValidScheduler(const Json& scheduler) {
    return scheduler.is_object() &&
           scheduler.value("schema", std::string()) == kSchedulerSchema &&
           scheduler.contains("jobs") && scheduler["jobs"].is_array() &&
           scheduler.contains("current") && scheduler["current"].is_object() &&
           scheduler.contains("view") && scheduler["view"].is_object() &&
           scheduler.contains("history") && scheduler["history"].is_array() &&
           scheduler.contains("counters") && scheduler["counters"].is_object() &&
           scheduler.contains("config") && scheduler["config"].is_object();
}

void Bump(Json& scheduler, const std::string& name, int delta = 1) {
    scheduler["counters"][name] = scheduler["counters"].value(name, 0) + delta;
}

// Every mutator answers with the scheduler document itself (u6_build_queue's shape) and
// puts its decision in `last`, so a caller that wraps the scheduler keeps one document
// instead of two copies of it.
Json Done(Json scheduler, Json decision) {
    scheduler["ok"] = true;
    scheduler["last"] = std::move(decision);
    return scheduler;
}

int JobIndex(const Json& scheduler, int job_id) {
    const Json& jobs = scheduler["jobs"];
    for (int index = 0; index < static_cast<int>(jobs.size()); ++index) {
        if (jobs[static_cast<std::size_t>(index)].value("job_id", -1) == job_id) return index;
    }
    return -1;
}

// --------------------------------------------------------------------------- //
// the publish gate
// --------------------------------------------------------------------------- //
struct GateResult {
    bool accept = false;
    std::string reason;
    Json gates = Json::object();
};

GateResult EvaluateGate(const Json& current, const Json& job) {
    GateResult result;
    const std::string want_epoch = job.value("session_epoch", std::string());
    const std::string want_digest = job.value("snapshot_digest", std::string());
    const int want_revision = job.value("draft_revision", -1);
    const int want_generation = job.value("generation", -1);

    const bool have = current.is_object();
    const std::string have_epoch = have ? current.value("session_epoch", std::string()) : "";
    const std::string have_digest =
        have ? current.value("snapshot_digest", std::string()) : "";
    const int have_revision = have ? current.value("draft_revision", -1) : -1;
    const int have_generation = have ? current.value("generation", -1) : -1;

    const bool epoch_ok = have && have_epoch == want_epoch;
    const bool digest_ok = have && have_digest == want_digest;
    const bool revision_ok = have && have_revision == want_revision;
    const bool generation_ok = have && have_generation == want_generation;

    result.gates = {
        {"session_epoch",
         {{"job", want_epoch}, {"current", have_epoch}, {"match", epoch_ok}}},
        {"snapshot_digest",
         {{"job", want_digest}, {"current", have_digest}, {"match", digest_ok}}},
        {"draft_revision",
         {{"job", want_revision}, {"current", have_revision}, {"match", revision_ok}}},
        {"generation",
         {{"job", want_generation}, {"current", have_generation}, {"match", generation_ok}}}};

    result.accept = epoch_ok && digest_ok && revision_ok && generation_ok;
    if (result.accept) {
        result.reason = "session epoch, snapshot digest, draft revision and request "
                        "generation all still match";
        return result;
    }
    // Name the first binding that moved: "the result was stale" without saying *what*
    // went stale cannot be debugged.
    std::string first;
    if (!have) {
        first = "the project has no published identity yet";
    } else if (!epoch_ok) {
        first = "session epoch moved (" + want_epoch + " -> " + have_epoch + ")";
    } else if (!digest_ok) {
        first = "snapshot/config digest moved (" + want_digest + " -> " + have_digest + ")";
    } else if (!revision_ok) {
        first = "draft revision moved (" + std::to_string(want_revision) + " -> " +
                std::to_string(have_revision) + ")";
    } else {
        first = "request generation moved (" + std::to_string(want_generation) + " -> " +
                std::to_string(have_generation) + ")";
    }
    result.reason = "discarded: " + first;
    return result;
}

Json ViewFor(const Json& scheduler, const std::string& project) {
    if (!scheduler["view"].contains(project) || !scheduler["view"][project].is_object()) {
        return {{"project", project},
                {"published", false},
                {"published_revision", -1},
                {"published_snapshot", ""},
                {"published_generation", -1},
                {"stale", false},
                {"stale_reason", ""},
                {"last_publish_ms", -1},
                {"last_failure", Json::object()}};
    }
    return scheduler["view"][project];
}

void SetView(Json& scheduler, const std::string& project, Json view) {
    view["project"] = project;
    scheduler["view"][project] = std::move(view);
}

int CountJobs(const Json& scheduler, const std::string& state,
              const std::string& project) {
    int count = 0;
    for (const auto& job : scheduler["jobs"]) {
        if (job.value("state", std::string()) != state) continue;
        if (!project.empty() && job.value("project", std::string()) != project) continue;
        ++count;
    }
    return count;
}

void PushHistory(Json& scheduler, int job_id, const std::string& kind,
                 const std::string& project, const std::string& verdict,
                 const std::string& detail, int now_ms) {
    scheduler["history"].push_back({{"job_id", job_id},
                                    {"kind", kind},
                                    {"project", project},
                                    {"verdict", verdict},
                                    {"detail", detail},
                                    {"at_ms", now_ms}});
    // The history is bounded: a scheduler that keeps every job forever leaks.
    constexpr std::size_t kHistoryCap = 256;
    if (scheduler["history"].size() > kHistoryCap) {
        scheduler["history"].erase(
            scheduler["history"].begin(),
            scheduler["history"].begin() +
                static_cast<std::ptrdiff_t>(scheduler["history"].size() - kHistoryCap));
    }
}

}  // namespace

// --------------------------------------------------------------------------- //
Json TaskKinds() {
    Json kinds = Json::array();
    for (const auto& item : KindTable()) {
        const KindSpec& spec = item.second;
        kinds.push_back({{"kind", item.first},
                         {"priority", spec.priority},
                         {"cancellable", spec.cancellable},
                         {"serialise_per_project", spec.serialise},
                         {"slot", spec.background ? "background" : "interactive"},
                         {"debounced", spec.debounce}});
    }
    return {{"schema", kSchedulerSchema},
            {"ok", true},
            {"kinds", kinds},
            {"counts", {{"kinds", static_cast<int>(kinds.size())}}},
            {"note", "lower priority runs first; an interactive job is the only kind that "
                     "may take the interactive slot, and a draft write is never torn down "
                     "once it starts"}};
}

Json SchedulerDefaults() {
    return {{"debounce_ms", DebounceMs()},
            {"interactive_slots", InteractiveSlots()},
            {"background_slots", BackgroundSlots()},
            {"queue_cap", QueueCap()},
            {"timeout_ms", TaskTimeoutMs()}};
}

Json CreateScheduler(const Json& config) {
    Json limits = SchedulerDefaults();
    if (config.is_object()) {
        for (const auto& item : config.items()) {
            if (item.value().is_number_integer()) limits[item.key()] = item.value();
        }
    }
    Json counters = Json::object();
    for (const char* name : {"submitted", "coalesced", "started", "completed",
                             "published", "discarded_stale", "failed", "cancelled",
                             "cancel_requested", "timed_out", "superseded", "evicted",
                             "refused_backpressure", "duplicate"}) {
        counters[name] = 0;
    }
    return {{"schema", kSchedulerSchema},
            {"ok", true},
            {"config", limits},
            {"next_job_id", 1},
            {"jobs", Json::array()},
            {"current", Json::object()},
            {"view", Json::object()},
            {"history", Json::array()},
            {"counters", counters}};
}

Json SetCurrent(Json scheduler, const Json& current) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    if (!current.is_object()) {
        return Refusal("scheduler.bad_current", "the current identity must be an object");
    }
    const std::string project = current.value("project", std::string());
    if (project.empty()) {
        return Refusal("scheduler.bad_current", "the current identity names no project");
    }
    const Json entry = {{"project", project},
                        {"session_epoch", current.value("session_epoch", std::string())},
                        {"snapshot_digest", current.value("snapshot_digest", std::string())},
                        {"draft_revision", current.value("draft_revision", 0)},
                        {"generation", current.value("generation", 0)}};
    scheduler["current"][project] = entry;

    Json view = ViewFor(scheduler, project);
    // A draft that moved past the published revision means the graph on screen belongs to
    // an older revision.  It stays visible - blanking it would be worse - but it is
    // marked, and the marker is what the UI shows.
    if (view.value("published", false) &&
        entry.value("generation", 0) > view.value("published_generation", -1)) {
        view["stale"] = true;
        view["stale_reason"] =
            "draft moved to revision " +
            std::to_string(entry.value("draft_revision", 0)) +
            " (published revision " +
            std::to_string(view.value("published_revision", -1)) + ")";
    }
    SetView(scheduler, project, view);
    return Done(scheduler, {{"decision", "current_set"}, {"project", project}});
}

Json SubmitTask(Json scheduler, const Json& task, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    if (!task.is_object()) {
        return Refusal("scheduler.bad_task", "a task must be an object");
    }
    const std::string kind = task.value("kind", std::string());
    const std::string project = task.value("project", std::string());
    if (!IsKnownKind(kind)) {
        return Refusal("scheduler.unknown_kind", "'" + kind + "' is not a task kind");
    }
    if (project.empty()) {
        return Refusal("scheduler.bad_task", "a task must name its project");
    }
    const int generation = task.value("generation", 0);
    const int revision = task.value("draft_revision", 0);
    // A free-form tag participates in dedup, so two *different* questions of the same kind can
    // be in flight for the same revision (a hover query for pin A and one for pin B are not
    // the same request).  Without a tag the key is (project, kind, generation, revision) and
    // the second one would be refused as a duplicate.
    const std::string tag = task.value("tag", std::string());

    // Dedup: the same (project, kind, tag) with the *same* generation is the same request.
    // With a newer generation it is a different one, so an older *pending* job is
    // superseded instead of being left to run and be discarded later.
    int duplicate_of = -1;
    for (int index = 0; index < static_cast<int>(scheduler["jobs"].size()); ++index) {
        Json& existing = scheduler["jobs"][static_cast<std::size_t>(index)];
        if (existing.value("kind", std::string()) != kind) continue;
        if (existing.value("project", std::string()) != project) continue;
        if (existing.value("tag", std::string()) != tag) continue;
        const std::string state = existing.value("state", std::string());
        if (state != "pending" && state != "running" && state != "cancelling") continue;
        if (existing.value("generation", 0) == generation &&
            existing.value("draft_revision", 0) == revision) {
            duplicate_of = existing.value("job_id", -1);
            break;
        }
        if (existing.value("generation", 0) > generation) continue;  // older request
        if (state == "pending") {
            existing["state"] = "superseded";
            existing["detail"] = "superseded by generation " + std::to_string(generation);
            Bump(scheduler, "superseded");
        }
        // A running job is left alone: the gate discards its result when it finishes, which
        // is cheaper and safer than tearing down work that may be one instruction from done.
    }
    if (duplicate_of >= 0) {
        Bump(scheduler, "duplicate");
        return Done(scheduler,
                    {{"decision", "duplicate"},
                     {"job_id", duplicate_of},
                     {"reason", "an equivalent job is already queued or running"}});
    }

    // Backpressure: the cap applies to *pending* jobs, and only jobs less important than the
    // incoming one may be evicted.  A prefetch is therefore sacrificeable; an interaction or
    // a draft write never is.
    const int cap = scheduler["config"].value("queue_cap", 64);
    const KindSpec incoming = SpecOf(kind);
    while (CountJobs(scheduler, "pending", std::string()) >= cap) {
        int victim = -1;
        int victim_priority = -1;
        int victim_job_id = 0;
        for (int index = 0; index < static_cast<int>(scheduler["jobs"].size()); ++index) {
            const Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
            if (job.value("state", std::string()) != "pending") continue;
            const KindSpec spec = SpecOf(job.value("kind", std::string()));
            if (spec.priority <= 1) continue;                  // never evicted
            if (spec.priority <= incoming.priority) continue;   // not less important
            const int job_id = job.value("job_id", 0);
            if (victim < 0 || spec.priority > victim_priority ||
                (spec.priority == victim_priority && job_id < victim_job_id)) {
                victim = index;
                victim_priority = spec.priority;
                victim_job_id = job_id;
            }
        }
        if (victim < 0) {
            Bump(scheduler, "refused_backpressure");
            return Refusal("scheduler.backpressure",
                           "the queue is at its cap of " + std::to_string(cap) +
                               " pending job(s) and nothing pending is less important "
                               "than this request");
        }
        scheduler["jobs"][static_cast<std::size_t>(victim)]["state"] = "evicted";
        scheduler["jobs"][static_cast<std::size_t>(victim)]["detail"] =
            "evicted to make room for " + kind + " of generation " +
            std::to_string(generation);
        Bump(scheduler, "evicted");
    }

    const int job_id = scheduler.value("next_job_id", 1);
    scheduler["next_job_id"] = job_id + 1;
    scheduler["jobs"].push_back(
        {{"job_id", job_id},
         {"kind", kind},
         {"project", project},
         {"session_epoch", task.value("session_epoch", std::string())},
         {"snapshot_digest", task.value("snapshot_digest", std::string())},
         {"draft_revision", revision},
         {"generation", generation},
         {"tag", tag},
         {"state", "pending"},
         {"priority", incoming.priority},
         {"cancellable", incoming.cancellable},
         {"serialise_per_project", incoming.serialise},
         {"slot", incoming.background ? "background" : "interactive"},
         {"submitted_ms", now_ms},
         {"started_ms", -1},
         {"deadline_ms", -1},
         {"finished_ms", -1},
         {"timeout_ms", scheduler["config"].value("timeout_ms", 120000)},
         {"detail", ""}});
    Bump(scheduler, "submitted");
    return Done(scheduler, {{"decision", "accepted"}, {"job_id", job_id}});
}

Json StartDueTasks(Json scheduler, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    const int interactive_slots = scheduler["config"].value("interactive_slots", 1);
    const int background_slots = scheduler["config"].value("background_slots", 2);
    const int debounce = scheduler["config"].value("debounce_ms", 200);
    Json started = Json::array();

    // Each pass starts at most one job, so a start cannot invalidate the accounting the
    // same pass computed; the loop ends when nothing can start.
    for (;;) {
        int running_interactive = 0;
        int running_background = 0;
        std::set<std::string> busy_projects;
        for (const auto& job : scheduler["jobs"]) {
            if (job.value("state", std::string()) != "running") continue;
            const KindSpec spec = SpecOf(job.value("kind", std::string()));
            if (spec.background) {
                ++running_background;
            } else {
                ++running_interactive;
            }
            if (spec.serialise) busy_projects.insert(job.value("project", std::string()));
        }

        int best = -1;
        int best_priority = 0;
        int best_job_id = 0;
        for (int index = 0; index < static_cast<int>(scheduler["jobs"].size()); ++index) {
            const Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
            if (job.value("state", std::string()) != "pending") continue;
            const KindSpec spec = SpecOf(job.value("kind", std::string()));
            if (spec.background) {
                if (running_background >= background_slots) continue;
            } else if (running_interactive >= interactive_slots) {
                continue;
            }
            if (spec.serialise &&
                busy_projects.count(job.value("project", std::string())) != 0) {
                continue;
            }
            if (spec.debounce && now_ms < job.value("submitted_ms", 0) + debounce) {
                continue;
            }
            const int job_id = job.value("job_id", 0);
            const bool better = best < 0 || spec.priority < best_priority ||
                                (spec.priority == best_priority && job_id < best_job_id);
            if (better) {
                best = index;
                best_priority = spec.priority;
                best_job_id = job_id;
            }
        }
        if (best < 0) break;

        Json& job = scheduler["jobs"][static_cast<std::size_t>(best)];
        job["state"] = "running";
        job["started_ms"] = now_ms;
        job["deadline_ms"] = now_ms + job.value("timeout_ms", 120000);
        Bump(scheduler, "started");
        started.push_back(job.value("job_id", 0));
    }

    return Done(scheduler, {{"decision", "started"}, {"started", started}});
}

Json CompleteTask(Json scheduler, int job_id, const Json& result, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    const int index = JobIndex(scheduler, job_id);
    if (index < 0) {
        return Refusal("scheduler.unknown_job",
                       "job " + std::to_string(job_id) + " is not in this scheduler");
    }
    Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
    const std::string state = job.value("state", std::string());
    if (state != "running" && state != "cancelling") {
        return Refusal("scheduler.unknown_job",
                       "job " + std::to_string(job_id) + " is " + state + ", not running");
    }
    const std::string kind = job.value("kind", std::string());
    const std::string project = job.value("project", std::string());
    Json view = ViewFor(scheduler, project);
    job["finished_ms"] = now_ms;

    // A job that reports its own failure takes the failure path: the last good graph is
    // kept and the reason is shown, never replaced by an empty one.
    if (result.is_object() && result.contains("ok") && !result.value("ok", true)) {
        const Json error = result.value("error", Json::object());
        const std::string code = error.value("code", std::string("failed"));
        const std::string message = error.value("message", std::string("the job failed"));
        const bool cancelled = code == "cancelled";
        job["state"] = cancelled ? "cancelled" : "failed";
        job["detail"] = code + ": " + message;
        Bump(scheduler, "completed");
        Bump(scheduler, cancelled ? "cancelled" : "failed");
        view["stale"] = true;
        view["stale_reason"] = message;
        view["last_failure"] = {{"job_id", job_id},
                                {"kind", kind},
                                {"code", code},
                                {"message", message},
                                {"at_ms", now_ms}};
        SetView(scheduler, project, view);
        PushHistory(scheduler, job_id, kind, project,
                    job["state"].get<std::string>(),
                    job["detail"].get<std::string>(), now_ms);
        // The decision carries the *reason*: a caller that only learns "not published" cannot
        // tell the user why, and "the job failed" with no message is not a diagnosis.
        return Done(scheduler,
                    {{"decision", cancelled ? "cancelled" : "failed"},
                     {"published", false},
                     {"job_id", job_id},
                     {"reason", message},
                     {"code", code},
                     {"kept_published_revision", view.value("published_revision", -1)}});
    }

    if (state == "cancelling") {
        // A cancelled job publishes nothing, whatever its result says.
        job["state"] = "cancelled";
        job["detail"] = "cancelled before publication";
        Bump(scheduler, "completed");
        Bump(scheduler, "cancelled");
        SetView(scheduler, project, view);
        PushHistory(scheduler, job_id, kind, project, "cancelled", job["detail"], now_ms);
        return Done(scheduler, {{"decision", "cancelled"}, {"job_id", job_id}});
    }

    // The gate: evaluated *before* the caller publishes what this job produced, because an
    // interactive edit legitimately moves the revision it is about to install.
    const Json current = scheduler["current"].value(project, Json::object());
    const GateResult gate = EvaluateGate(current, job);

    if (!gate.accept) {
        job["state"] = "discarded";
        job["detail"] = gate.reason;
        Bump(scheduler, "completed");
        Bump(scheduler, "discarded_stale");
        // The shown graph is older than the draft: keep it, mark it.
        view["stale"] = true;
        view["stale_reason"] = gate.reason;
        SetView(scheduler, project, view);
        PushHistory(scheduler, job_id, kind, project, "discarded", gate.reason, now_ms);
        return Done(scheduler, {{"decision", "discarded"},
                                {"job_id", job_id},
                                {"published", false},
                                {"reason", gate.reason},
                                {"gates", gate.gates},
                                {"kept_published_revision",
                                 view.value("published_revision", -1)}});
    }

    job["state"] = "completed";
    job["detail"] = "published";
    Bump(scheduler, "completed");
    Bump(scheduler, "published");
    const int published_revision =
        result.is_object() ? result.value("revision", job.value("draft_revision", 0))
                           : job.value("draft_revision", 0);
    // A read-only query answers a question; it does not publish a graph.  Letting a hover
    // update `published_revision` and clear the stale marker would report the canvas as
    // up to date when nothing of the kind happened.
    const bool publishes_view = kind != "prefetch";
    if (publishes_view) {
        view["published"] = true;
        view["published_revision"] = published_revision;
        view["published_snapshot"] =
            result.is_object()
                ? result.value("snapshot_digest",
                               job.value("snapshot_digest", std::string()))
                : job.value("snapshot_digest", std::string());
        view["published_generation"] = job.value("generation", 0);
        view["last_publish_ms"] = now_ms;
        view["stale"] = false;
        view["stale_reason"] = "";
        SetView(scheduler, project, view);
    }
    PushHistory(scheduler, job_id, kind, project, "published", "", now_ms);
    return Done(scheduler, {{"decision", "published"},
                            {"job_id", job_id},
                            {"published", true},
                            {"view_published", publishes_view},
                            {"revision", published_revision},
                            {"gates", gate.gates}});
}

Json FailTask(Json scheduler, int job_id, const Json& error, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    const int index = JobIndex(scheduler, job_id);
    if (index < 0) {
        return Refusal("scheduler.unknown_job",
                       "job " + std::to_string(job_id) + " is not in this scheduler");
    }
    Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
    const std::string kind = job.value("kind", std::string());
    const std::string project = job.value("project", std::string());
    Json view = ViewFor(scheduler, project);
    const std::string code = error.is_object()
                                 ? error.value("code", std::string("failed"))
                                 : std::string("failed");
    const std::string message =
        error.is_object() ? error.value("message", std::string("the job failed"))
                          : std::string("the job failed");
    const bool cancelled = code == "cancelled";
    job["state"] = cancelled ? "cancelled" : "failed";
    job["detail"] = code + ": " + message;
    job["finished_ms"] = now_ms;
    Bump(scheduler, "completed");
    Bump(scheduler, cancelled ? "cancelled" : "failed");
    view["stale"] = true;
    view["stale_reason"] = message;
    view["last_failure"] = {{"job_id", job_id},
                            {"kind", kind},
                            {"code", code},
                            {"message", message},
                            {"at_ms", now_ms}};
    SetView(scheduler, project, view);
    PushHistory(scheduler, job_id, kind, project, job["state"].get<std::string>(),
                job["detail"].get<std::string>(), now_ms);
    return Done(scheduler,
                {{"decision", cancelled ? "cancelled" : "failed"},
                 {"job_id", job_id},
                 {"kept_published_revision", view.value("published_revision", -1)}});
}

Json CancelTask(Json scheduler, int job_id, const std::string& reason, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    const int index = JobIndex(scheduler, job_id);
    if (index < 0) {
        return Refusal("scheduler.unknown_job",
                       "job " + std::to_string(job_id) + " is not in this scheduler");
    }
    Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
    const std::string state = job.value("state", std::string());
    if (state == "pending") {
        // A queued job never started, so dropping it needs no gate and no grace.
        job["state"] = "cancelled";
        job["detail"] = reason.empty() ? "cancelled while queued" : reason;
        job["finished_ms"] = now_ms;
        Bump(scheduler, "cancelled");
        return Done(scheduler, {{"decision", "dropped"}, {"job_id", job_id}});
    }
    if (state == "cancelling") {
        return Done(scheduler, {{"decision", "already_cancelling"}, {"job_id", job_id}});
    }
    if (state != "running") {
        return Done(scheduler, {{"decision", "no_effect"},
                                {"job_id", job_id},
                                {"reason", "job is already " + state}});
    }
    if (!job.value("cancellable", true)) {
        return Refusal("scheduler.not_cancellable",
                       "a " + job.value("kind", std::string()) +
                           " job is not interrupted once it started: it is finished, or "
                           "recovered from its journal");
    }
    job["state"] = "cancelling";
    job["detail"] = reason.empty() ? "cancel requested" : reason;
    Bump(scheduler, "cancel_requested");
    return Done(scheduler, {{"decision", "cancel_requested"}, {"job_id", job_id}});
}

Json CancelGeneration(Json scheduler, const std::string& project, int max_generation,
                      int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    if (project.empty()) {
        return Refusal("scheduler.bad_task", "a cancel needs a project");
    }
    Json affected = Json::array();
    Json kept = Json::array();
    for (int index = 0; index < static_cast<int>(scheduler["jobs"].size()); ++index) {
        Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
        if (job.value("project", std::string()) != project) continue;
        const std::string state = job.value("state", std::string());
        if (state != "pending" && state != "running") continue;
        if (job.value("generation", 0) > max_generation) {
            // A job submitted after the keystroke that asked for the cancel is not the job
            // the user cancelled.
            kept.push_back(job.value("job_id", 0));
            continue;
        }
        if (state == "pending") {
            job["state"] = "cancelled";
            job["detail"] = "cancelled by generation sweep";
            job["finished_ms"] = now_ms;
            Bump(scheduler, "cancelled");
            affected.push_back(job.value("job_id", 0));
            continue;
        }
        if (!job.value("cancellable", true)) {
            kept.push_back(job.value("job_id", 0));
            continue;
        }
        job["state"] = "cancelling";
        job["detail"] = "cancel requested by generation sweep";
        Bump(scheduler, "cancel_requested");
        affected.push_back(job.value("job_id", 0));
    }
    return Done(scheduler, {{"decision", "swept"},
                            {"cancelled_or_cancelling", affected},
                            {"untouched", kept}});
}

Json TickTasks(Json scheduler, int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    Json expired = Json::array();
    for (int index = 0; index < static_cast<int>(scheduler["jobs"].size()); ++index) {
        Json& job = scheduler["jobs"][static_cast<std::size_t>(index)];
        if (job.value("state", std::string()) != "running") continue;
        const int deadline = job.value("deadline_ms", -1);
        if (deadline < 0 || now_ms < deadline) continue;
        job["state"] = "timed_out";
        job["detail"] = "deadline expired at " + std::to_string(deadline) + " ms";
        job["finished_ms"] = now_ms;
        Bump(scheduler, "timed_out");
        Bump(scheduler, "completed");
        const std::string project = job.value("project", std::string());
        Json view = ViewFor(scheduler, project);
        view["stale"] = true;
        view["stale_reason"] = "job " + std::to_string(job.value("job_id", 0)) +
                               " timed out; the shown graph is the last published one";
        view["last_failure"] = {{"job_id", job.value("job_id", 0)},
                                {"kind", job.value("kind", std::string())},
                                {"code", "timed_out"},
                                {"message", job["detail"]},
                                {"at_ms", now_ms}};
        SetView(scheduler, project, view);
        expired.push_back(job.value("job_id", 0));
    }
    return Done(scheduler, {{"decision", "ticked"}, {"timed_out", expired}});
}

Json MarkStale(Json scheduler, const std::string& project, const std::string& reason,
               int now_ms) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    if (project.empty()) {
        return Refusal("scheduler.bad_task", "an invalidation needs a project");
    }
    Json view = ViewFor(scheduler, project);
    view["stale"] = true;
    view["stale_reason"] = reason;
    view["invalidated_ms"] = now_ms;
    SetView(scheduler, project, view);
    return Done(scheduler, {{"decision", "marked_stale"}, {"project", project}});
}

Json SchedulerState(const Json& scheduler) {
    if (!ValidScheduler(scheduler)) {
        return Refusal("scheduler.bad_scheduler", "not a performance task scheduler");
    }
    Json projects = Json::array();
    std::set<std::string> names;
    for (const auto& item : scheduler["current"].items()) names.insert(item.key());
    for (const auto& item : scheduler["view"].items()) names.insert(item.key());
    for (const auto& job : scheduler["jobs"]) {
        names.insert(job.value("project", std::string()));
    }
    for (const std::string& project : names) {
        if (project.empty()) continue;
        const Json view = ViewFor(scheduler, project);
        Json running = Json::array();
        Json pending = Json::array();
        for (const auto& job : scheduler["jobs"]) {
            if (job.value("project", std::string()) != project) continue;
            const std::string state = job.value("state", std::string());
            if (state == "running" || state == "cancelling") {
                running.push_back(job.value("job_id", 0));
            } else if (state == "pending") {
                pending.push_back(job.value("job_id", 0));
            }
        }
        const Json current = scheduler["current"].value(project, Json::object());
        std::string status;
        if (!view.value("published", false)) {
            status = (view.value("stale", false) ||
                      !view.value("last_failure", Json::object()).empty())
                         ? "error"
                         : "empty";
        } else if (view.value("stale", false)) {
            status = (running.empty() && pending.empty()) ? "stale" : "updating";
        } else {
            status = "ready";
        }
        projects.push_back(
            {{"project", project},
             {"status", status},
             {"stale", view.value("stale", false)},
             {"stale_reason", view.value("stale_reason", std::string())},
             {"published", view.value("published", false)},
             {"published_revision", view.value("published_revision", -1)},
             {"published_generation", view.value("published_generation", -1)},
             {"current_revision", current.value("draft_revision", -1)},
             {"current_generation", current.value("generation", -1)},
             {"running", running},
             {"pending", pending},
             {"last_failure", view.value("last_failure", Json::object())}});
    }
    const int cap = scheduler["config"].value("queue_cap", 64);
    const int pending_total = CountJobs(scheduler, "pending", std::string());
    return {{"schema", kSchedulerSchema},
            {"ok", true},
            {"config", scheduler["config"]},
            {"projects", projects},
            {"counters", scheduler["counters"]},
            {"queue", {{"pending", pending_total},
                       {"running", CountJobs(scheduler, "running", std::string())},
                       {"cancelling", CountJobs(scheduler, "cancelling", std::string())},
                       {"cap", cap},
                       {"occupancy", cap > 0 ? static_cast<double>(pending_total) /
                                                   static_cast<double>(cap)
                                             : 0.0}}},
            {"history", scheduler["history"]},
            {"note", "`updating` and `stale` mean the canvas is showing a published "
                     "revision that is older than the draft; it is never presented as the "
                     "current one"}};
}

Json PublishGateDecision(const Json& current, const Json& job) {
    const GateResult gate = EvaluateGate(current, job);
    return {{"schema", kSchedulerSchema},
            {"ok", true},
            {"accept", gate.accept},
            {"reason", gate.reason},
            {"gates", gate.gates}};
}

}  // namespace sigflow::graph_edit::perf
