#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U7.6: semantic groups, and what a group selection means for a candidate.
//
// A user action becomes a **group**: the operations it contains, the objects it touches,
// the files it writes, and the dependencies it drags along.  The selection of groups is
// frozen into a digest, and a candidate is only valid while that digest matches - so
// ticking another group **invalidates** the previous candidate instead of quietly applying
// a patch computed for a different set.
//
// Two promises are structural here rather than procedural:
//   * cancelling writes nothing (the apply plan for `cancel` has no steps at all);
//   * the write plan never touches the user's Git index and never commits.
using Json = nlohmann::json;

inline constexpr const char* kGroupSchema = "sigflow.ir/semantic-groups/1";

// Builds the group set from a patch plan (`plan.candidates[].changes`) and the operations.
// Refusals: `groups.no_groups`, `groups.bad_ops`.
Json CreateGroupSet(const Json& plan, const Json& ops);

// Enables or disables one group.  The selection digest changes, and the answer says that
// regeneration is required.
Json ToggleGroup(const Json& set, const std::string& group_id, bool enabled);

// Records a candidate against the current selection.  The candidate keeps the digest it
// was computed for.
Json RecordCandidate(const Json& set, const Json& candidate);

// Whether a recorded candidate still matches the selection.
// Refusals: `groups.candidate_stale` (with the two digests).
Json CheckCandidateValid(const Json& set, const Json& candidate);

// `mode` is "apply" or "cancel".  Cancel produces a plan with no steps; apply produces one
// step per file, with digests, and states that no VCS action is taken.
Json PlanGroupApply(const Json& set, const Json& candidate, const std::string& mode);

}  // namespace sigflow::graph_edit
