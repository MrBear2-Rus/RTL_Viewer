#pragma once

// Performance U9.1 — the background task scheduler and its publish gate.
//
// This is the policy half of "slow work leaves the UI thread".  It is a pure module: the
// caller supplies the clock (`now_ms`) and does the work, and the whole policy is
// therefore testable without a thread, a sleep or a wx event loop.  That is deliberate -
// the interesting failures here are ordering failures (an old result overwriting a new
// draft, a cancel racing a newer request), and they are reproducible only when the clock
// is an argument instead of the wall.
//
// The single rule the module exists for is the publish gate.  A finished job may be
// published only while *all four* of these still match the project's current state:
//
//     session epoch  +  snapshot/config digest  +  draft revision  +  request generation
//
// A result that misses one of them is discarded and says which one, because "the graph
// jumped back one revision while I was dragging" is a bug that a silently-dropped result
// would hide.
//
// The gate is evaluated *before* the caller publishes the state its own job produced: an
// interactive edit legitimately changes the draft revision, so the comparison is against
// the tuple the job was started with, not the tuple it is about to install.
//
// Cancellation, timeouts and failures all keep the last good result and mark the project
// stale.  Nothing here ever blanks a canvas or invents a graph.
//
// Every mutator returns the scheduler document itself (the shape `u6_build_queue` uses)
// and puts its decision in `last`; a refusal is `{ok:false, refusal:{code, message}}` and
// leaves the caller's document untouched.

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::perf {

using Json = nlohmann::json;

inline constexpr const char* kSchedulerSchema = "sigflow.ir/perf-scheduler/1";

// The task kinds, with the four properties the scheduler needs:
//   priority        lower runs first; interactive is 0
//   cancellable     whether a queued or running job may be cancelled
//   serialise       one at a time per project (everything that writes the draft)
//   background      true -> background slot class, false -> interactive class
//   debounce        whether the input debounce window applies before it may start
Json TaskKinds();

// {debounce_ms, interactive_slots, background_slots, queue_cap, timeout_ms}
// Creates an empty scheduler for those limits.
Json CreateScheduler(const Json& config = Json());

// The five limits the scheduler is willing to accept from the environment.
Json SchedulerDefaults();

// Publishes the project's current identity:
// {project, session_epoch, snapshot_digest, draft_revision, generation}
//
// A larger `generation` than the published one marks the view `updating`: the previous
// graph stays on screen and is explicitly stale instead of silently presented as current.
Json SetCurrent(Json scheduler, const Json& current);

// {kind, project, session_epoch, snapshot_digest, draft_revision, generation}
//
// Refusals: `scheduler.bad_task`, `scheduler.unknown_kind`, `scheduler.duplicate`,
//           `scheduler.backpressure`, `scheduler.bad_scheduler`.
// A newer generation of the same (project, kind) supersedes a pending job in place
// (`coalesced`), and a submission inside the debounce window is coalesced the same way,
// so a fast typist queues one build, not forty.
Json SubmitTask(Json scheduler, const Json& task, int now_ms);

// Starts whatever may start now: priority order, slot classes, per-project write
// serialisation, debounce window.  Started jobs are marked `running`; `last.started` lists
// their ids.
Json StartDueTasks(Json scheduler, int now_ms);

// The job finished.  The publish gate decides whether its result may be shown:
// `last.decision` is `"published"` or `"discarded"`, and `last.gates` names which of the
// four bindings matched.  A discarded result leaves the published graph untouched and
// marks the project stale.
Json CompleteTask(Json scheduler, int job_id, const Json& result, int now_ms);

// The job failed.  The last good graph is kept, the project is marked stale with the
// reason, and the failure is reported - never turned into an empty canvas.
Json FailTask(Json scheduler, int job_id, const Json& error, int now_ms);

// Asks a job to stop.  A queued job is dropped immediately; a running job is marked
// `cancelling` when it is cancellable, and is refused when the kind is not (a commit in
// its irreversible stage is finished, not torn down).
// Refusals: `scheduler.unknown_job`, `scheduler.not_cancellable`.
Json CancelTask(Json scheduler, int job_id, const std::string& reason, int now_ms);

// Cancels every queued/running job of one project whose generation is <= `max_generation`.
// This is the shape a real "the user typed again" cancel takes: it must not touch a job
// that was submitted after the keystroke that asked for the cancel.
Json CancelGeneration(Json scheduler, const std::string& project, int max_generation,
                      int now_ms);

// Advances the clock: running jobs past their deadline become `timed_out`, and the
// project is marked stale.
Json TickTasks(Json scheduler, int now_ms);

// External invalidation (the file changed on disk, the tool version moved, the config was
// edited).  Not a job, but the same consequence: the shown graph is no longer current.
Json MarkStale(Json scheduler, const std::string& project, const std::string& reason,
               int now_ms);

// What the UI should say: per project `{status, stale, stale_reason, published_revision,
// running[], pending[]}` plus queue occupancy and the counter set.
Json SchedulerState(const Json& scheduler);

// The gate as a standalone question, so a test can ask it without a scheduler:
// returns {accept, reason, gates:{session_epoch, snapshot_digest, draft_revision,
// generation}}.
Json PublishGateDecision(const Json& current, const Json& job);

}  // namespace sigflow::graph_edit::perf
