#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.3: idempotent recovery.
//
// After a crash the journal says what was *meant*; the file says what *is*.  Comparing the
// two classifies each file as:
//   * `old`    - the file still holds the previous content (the change never landed);
//   * `new`    - the change is in place;
//   * `third_party` - someone else edited the file after the crash;
//   * `missing`     - the file is gone.
//
// Recovery then refuses to touch a `third_party` file.  Overwriting it would delete work
// that has nothing to do with this transaction - the one thing a recovery must never do.
//
// Recovery is also **idempotent**: running it twice leaves the same state and reports
// `no_changes` the second time, so a startup that recovers twice is not a hazard.
using Json = nlohmann::json;

inline constexpr const char* kRecoverySchema = "sigflow.ir/recovery/1";

// Per-file classification, plus the journal and backup presence.
// Refusals: `recovery.no_journal`.
Json ClassifyRecovery(const Json& wal);

// What recovery would do, without doing it.
// Refusals: `recovery.no_journal`.
Json PlanRecovery(const Json& wal);

// Performs the plan.  Third-party files are skipped and listed; the journal and its backups
// are kept, because a recovery that deletes its own evidence cannot be audited.
// Refusals: `recovery.no_journal`, `recovery.apply_failed`.
Json ApplyRecovery(const Json& wal);

}  // namespace sigflow::graph_edit
