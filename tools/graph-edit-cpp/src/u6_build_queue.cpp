#include "graph_edit/u6_build_queue.h"

#include <algorithm>
#include <string>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kBuildQueueSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

void Note(Json* queue, const std::string& kind, const std::string& message, int now_ms) {
    (*queue)["events"].push_back(
        {{"kind", kind}, {"message", message}, {"at_ms", now_ms}});
}

}  // namespace

Json CreateBuildQueue(int debounce_ms, int timeout_ms) {
    return {{"schema", kBuildQueueSchema},
            {"ok", true},
            {"debounce_ms", debounce_ms},
            {"timeout_ms", timeout_ms},
            {"seq", 0},
            {"pending", nullptr},
            {"running", nullptr},
            {"published", nullptr},
            {"stale", true},
            {"stale_reason", "nothing has been built yet"},
            {"graph", nullptr},
            {"events", Json::array()},
            {"counts", {{"submitted", 0}, {"coalesced", 0}, {"started", 0},
                        {"published", 0}, {"failed", 0}, {"cancelled", 0},
                        {"timed_out", 0}, {"discarded", 0}}}};
}

Json SubmitBuild(Json queue, int revision, const std::string& snapshot_digest, int now_ms) {
    if (!queue.is_object() || !queue.contains("events")) {
        return Refusal("build.invalid_queue", "the queue is not a build queue");
    }
    if (revision < 0) {
        return Refusal("build.bad_revision", "a build needs a non-negative revision");
    }
    // Same revision twice is not a new request: the second one would publish the same
    // graph, so it is refused instead of queued.
    if (queue.contains("published") && !queue["published"].is_null() &&
        queue["published"].value("revision", -1) == revision) {
        return Refusal("build.already_published",
                       "revision " + std::to_string(revision) +
                           " is already published; nothing to rebuild");
    }
    if (queue.contains("running") && !queue["running"].is_null() &&
        queue["running"].value("revision", -1) == revision) {
        return Refusal("build.already_running",
                       "revision " + std::to_string(revision) + " is already building");
    }
    queue["seq"] = queue.value("seq", 0) + 1;
    Json pending = {{"job_id", queue.value("seq", 0)},
                    {"revision", revision},
                    {"snapshot_digest", snapshot_digest},
                    {"submitted_at_ms", now_ms}};
    if (queue.contains("pending") && !queue["pending"].is_null()) {
        // Debounce: the newer request replaces the older one, and the fact is counted so
        // "we dropped your build" is never silent.
        queue["counts"]["coalesced"] = queue["counts"]["coalesced"].get<int>() + 1;
        Note(&queue, "coalesced",
             "revision " + std::to_string(queue["pending"].value("revision", -1)) +
                 " was replaced by revision " + std::to_string(revision) + " before it "
                 "started",
             now_ms);
    }
    queue["pending"] = pending;
    queue["counts"]["submitted"] = queue["counts"]["submitted"].get<int>() + 1;
    queue["ok"] = true;
    return queue;
}

Json StartDueBuild(Json queue, int now_ms) {
    if (!queue.is_object() || !queue.contains("events")) {
        return Refusal("build.invalid_queue", "the queue is not a build queue");
    }
    if (!queue.contains("pending") || queue["pending"].is_null()) {
        return queue;                                   // nothing to start
    }
    if (queue.contains("running") && !queue["running"].is_null()) {
        return queue;                                   // one build at a time
    }
    const int submitted = queue["pending"].value("submitted_at_ms", 0);
    const int debounce = queue.value("debounce_ms", 250);
    if (now_ms - submitted < debounce) {
        return queue;                                   // still typing
    }
    Json running = queue["pending"];
    running["started_at_ms"] = now_ms;
    running["deadline_ms"] = now_ms + queue.value("timeout_ms", 120000);
    queue["running"] = running;
    queue["pending"] = nullptr;
    queue["counts"]["started"] = queue["counts"]["started"].get<int>() + 1;
    Note(&queue, "started",
         "revision " + std::to_string(running.value("revision", -1)) + " started", now_ms);
    queue["ok"] = true;
    return queue;
}

Json CompleteBuild(Json queue, int job_id, bool ok, int now_ms, const Json& graph,
                   const std::string& error) {
    if (!queue.is_object() || !queue.contains("events")) {
        return Refusal("build.invalid_queue", "the queue is not a build queue");
    }
    if (!queue.contains("running") || queue["running"].is_null() ||
        queue["running"].value("job_id", -1) != job_id) {
        return Refusal("build.unknown_job",
                       "no running build with job id " + std::to_string(job_id));
    }
    const Json running = queue["running"];
    queue["running"] = nullptr;
    if (!ok) {
        // A failed build keeps the last good graph.  Blanking the canvas would lose the
        // user's view along with the compile error.
        queue["counts"]["failed"] = queue["counts"]["failed"].get<int>() + 1;
        queue["stale"] = true;
        queue["stale_reason"] = error.empty() ? "the build failed" : error;
        Note(&queue, "failed",
             "revision " + std::to_string(running.value("revision", -1)) +
                 " failed: " + queue["stale_reason"].get<std::string>(),
             now_ms);
        queue["ok"] = true;
        return queue;
    }
    // The publish gate: only the revision that is still current may reach the canvas.
    const int built = running.value("revision", -1);
    int newest = built;
    if (queue.contains("pending") && !queue["pending"].is_null()) {
        newest = std::max(newest, queue["pending"].value("revision", -1));
    }
    if (queue.contains("published") && !queue["published"].is_null()) {
        newest = std::max(newest, queue["published"].value("revision", -1));
    }
    if (built < newest) {
        queue["counts"]["discarded"] = queue["counts"]["discarded"].get<int>() + 1;
        Note(&queue, "discarded",
             "revision " + std::to_string(built) + " finished after revision " +
                 std::to_string(newest) + " was requested; its graph was not published",
             now_ms);
        queue["ok"] = true;
        return queue;
    }
    queue["graph"] = graph;
    queue["published"] = {{"revision", built},
                          {"job_id", job_id},
                          {"snapshot_digest", running.value("snapshot_digest", "")},
                          {"published_at_ms", now_ms}};
    queue["stale"] = false;
    queue["stale_reason"] = "";
    queue["counts"]["published"] = queue["counts"]["published"].get<int>() + 1;
    Note(&queue, "published", "revision " + std::to_string(built) + " published", now_ms);
    queue["ok"] = true;
    return queue;
}

Json CancelBuild(Json queue, int job_id, int now_ms) {
    if (!queue.is_object() || !queue.contains("events")) {
        return Refusal("build.invalid_queue", "the queue is not a build queue");
    }
    if (queue.contains("running") && !queue["running"].is_null() &&
        queue["running"].value("job_id", -1) == job_id) {
        queue["running"] = nullptr;
        queue["counts"]["cancelled"] = queue["counts"]["cancelled"].get<int>() + 1;
        // A cancelled build leaves whatever was last published in place, still marked
        // stale because it no longer matches the code.
        queue["stale"] = true;
        queue["stale_reason"] = "the build was cancelled";
        Note(&queue, "cancelled", "job " + std::to_string(job_id) + " cancelled", now_ms);
        queue["ok"] = true;
        return queue;
    }
    if (queue.contains("pending") && !queue["pending"].is_null() &&
        queue["pending"].value("job_id", -1) == job_id) {
        queue["pending"] = nullptr;
        queue["counts"]["cancelled"] = queue["counts"]["cancelled"].get<int>() + 1;
        Note(&queue, "cancelled", "pending job " + std::to_string(job_id) + " cancelled",
             now_ms);
        queue["ok"] = true;
        return queue;
    }
    return Refusal("build.unknown_job",
                   "no pending or running build with job id " + std::to_string(job_id));
}

Json TickBuildQueue(Json queue, int now_ms) {
    if (!queue.is_object() || !queue.contains("events")) {
        return Refusal("build.invalid_queue", "the queue is not a build queue");
    }
    if (!queue.contains("running") || queue["running"].is_null()) return queue;
    const int deadline = queue["running"].value("deadline_ms", 0);
    if (now_ms < deadline) return queue;
    const Json running = queue["running"];
    queue["running"] = nullptr;
    queue["counts"]["timed_out"] = queue["counts"]["timed_out"].get<int>() + 1;
    queue["stale"] = true;
    queue["stale_reason"] =
        "the build of revision " + std::to_string(running.value("revision", -1)) +
        " timed out after " + std::to_string(queue.value("timeout_ms", 0)) + " ms";
    Note(&queue, "timed_out", queue["stale_reason"].get<std::string>(), now_ms);
    queue["ok"] = true;
    return queue;
}

Json BuildQueueState(const Json& queue) {
    const Json published = queue.contains("published") && !queue["published"].is_null()
                               ? queue["published"]
                               : Json(nullptr);
    return {{"schema", kBuildQueueSchema},
            {"ok", true},
            {"graph", queue.contains("graph") ? queue["graph"] : Json(nullptr)},
            {"stale", queue.value("stale", true)},
            {"stale_reason", queue.value("stale_reason", "")},
            {"published_revision",
             published.is_null() ? -1 : published.value("revision", -1)},
            {"building", queue.contains("running") && !queue["running"].is_null()},
            {"pending", queue.contains("pending") && !queue["pending"].is_null()},
            {"counts", queue.value("counts", Json::object())},
            {"events", queue.value("events", Json::array())}};
}

}  // namespace sigflow::graph_edit
