#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U6.2: the code -> IR -> graph build queue.
//
// The editor types continuously, so builds are debounced, run one at a time, can be
// cancelled, and can time out.  The rule that makes the whole thing trustworthy is the
// publish gate: a build result is published **only** if it was started for the revision
// that is still current.  A result for an older revision is discarded and says so, and a
// failed build keeps the last good graph and marks it `stale` instead of blanking the
// canvas.
//
// The module is pure: the caller supplies the clock (`now_ms`) and runs the build.  That
// keeps the policy testable without threads or sleeping.
using Json = nlohmann::json;

inline constexpr const char* kBuildQueueSchema = "sigflow.ir/build-queue/1";

// A queue with no jobs and no published graph.
Json CreateBuildQueue(int debounce_ms = 250, int timeout_ms = 120000);

// Asks for a build of `revision`.  A submission inside the debounce window replaces the
// pending one (counted as `coalesced`).  Refuses when a build with the same revision is
// already running or already published.
Json SubmitBuild(Json queue, int revision, const std::string& snapshot_digest, int now_ms);

// Starts the pending build when the debounce window has elapsed.  Returns the queue with
// `running` set, or unchanged when nothing may start yet.
Json StartDueBuild(Json queue, int now_ms);

// The build finished.  `graph` is required when `ok`; on failure the previous graph is
// kept and the view is marked stale with the reason.
Json CompleteBuild(Json queue, int job_id, bool ok, int now_ms, const Json& graph = Json(),
                   const std::string& error = "");

// The caller decided to stop the running build.
Json CancelBuild(Json queue, int job_id, int now_ms);

// Advances the clock: a running build past its timeout is failed as `timed_out`.
Json TickBuildQueue(Json queue, int now_ms);

// What the canvas should show: the published graph and whether it is stale.
Json BuildQueueState(const Json& queue);

}  // namespace sigflow::graph_edit
