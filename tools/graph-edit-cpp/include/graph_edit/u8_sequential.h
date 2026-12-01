#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.4: sequential edits and state mapping.
//
// A combinational change is local; a sequential one is not.  Changing an async reset, an
// initial state, an FSM encoding or a memory's read/write schedule changes **which state
// means what**, and no amount of simulation equivalence shows that the mapping is the one
// the user intended.
//
// So the assumptions a sequential proof relies on are recorded explicitly (clocks, resets,
// latches, CDC, fairness, state mapping), and an edit whose proof does not establish the
// state mapping may be previewed but **not committed**. That is the whole point of this
// module: an insufficient sequential proof must not reach the write path.
using Json = nlohmann::json;

inline constexpr const char* kSequentialSchema = "sigflow.ir/sequential-proof/1";

// What the design's sequential structure actually is, so an assumption list can be checked
// against it instead of being asserted.
// Refusals: `sequential.unknown_definition`.
Json SequentialAssumptions(const Json& graph, const std::string& definition);

// `request` = {"edit_class": "single_clock"|"async_reset"|"init_state"|"fsm_recoding"|
//                            "memory"|"multi_clock",
//              "proof": {"status": ..., "state_mapping": {...}, "cdc": {...},
//                        "fairness": {...}},
//              "definition": ...}
// Refusals: `sequential.unknown_class`.
Json CheckSequentialProof(const Json& request);

}  // namespace sigflow::graph_edit
