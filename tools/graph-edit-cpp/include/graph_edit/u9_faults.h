#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.4: the fault matrix.
//
// Every write goes through the journal, so every failure has a **decidable** state
// afterwards.  This module names the injection points and provides the checks that decide
// whether the result is trustworthy:
//   * a candidate that was edited after the journal was written must not be committed;
//   * a file replaced by someone else must not be overwritten by a recovery;
//   * a write that fails (permissions, no space, a directory in the way) must leave the
//     journal intact so the next start can still decide.
// Physical power loss is explicitly **not** tested: there is no way to inject it here, and
// claiming otherwise would be a lie.
using Json = nlohmann::json;

inline constexpr const char* kFaultSchema = "sigflow.ir/fault-matrix/1";

// The injection points, with what each one is expected to leave behind.
Json FaultPoints();

// Whether the candidate still matches what the journal recorded before committing.  A
// mismatch means the candidate was tampered with and must not be written.
// Refusals: `fault.candidate_tampered`, `fault.bad_journal`.
Json CheckCandidateIntegrity(const Json& wal);

// A verdict on a post-fault state: `decided` when the journal is readable and classifies,
// `undecided` when it does not - which is itself the answer callers must handle.
// Refusals: `fault.no_journal`.
Json FaultVerdict(const Json& wal);

}  // namespace sigflow::graph_edit
