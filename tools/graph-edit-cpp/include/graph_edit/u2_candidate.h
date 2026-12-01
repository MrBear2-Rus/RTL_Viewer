#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Structural identity of a graph document (ported from sg_candidate.py's
// `structure_digest` / `compare_candidate_ir`).
//
// Two properties matter and are both tested:
//   * *order independent* - the tables are sorted by object id, so a re-elaboration
//     that only permutes its arrays produces the same digest;
//   * *telemetry free* - `pass_observations` / `transformation_events` are synthesis
//     telemetry, not design content, and an edit marks them stale; including them
//     would make a correct candidate look different from the edited IR.
using Json = nlohmann::json;

// The design content of one graph, with the tables sorted by id.
Json StructuralPayload(const Json& graph);

// SHA-256 of the canonical structural payload.
std::string StructuralDigest(const Json& graph);

// One semantic change group per operation, with the dependencies a partial commit
// needs (ported from sg_candidate.change_groups): a `connect` depends on the
// groups that created the objects it references, so a partial selection cannot be
// built alone.
Json ChangeGroups(const Json& draft);

// The operations covered by `selected` group ids (all operations when empty).
Json SelectedOps(const Json& draft, const std::vector<std::string>& selected);

// Compares a re-elaborated candidate against the edited IR. `status` is "match" or
// "mismatch"; on a mismatch `differences` lists what changed per table so the report
// says *why*, not just that it did.
Json CompareCandidateIr(const Json& candidate_graph, const Json& expected_graph);

}  // namespace sigflow::graph_edit
