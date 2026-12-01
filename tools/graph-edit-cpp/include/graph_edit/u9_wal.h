#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.2: the write-ahead log.
//
// A multi-file change cannot be made physically atomic on a filesystem, so this module does
// not pretend otherwise.  What it provides is **recoverability**:
//   * the journal is written before anything is replaced;
//   * every file is backed up before it is touched, with its old and new digest;
//   * the file order is recorded, so a recovery knows what had happened;
//   * each phase is appended, so a crash leaves a readable record instead of a guess.
// A recovery can therefore decide "completed", "roll back" or "needs attention" - and the
// guarantee it reports is `recoverable`, never `atomic`.
using Json = nlohmann::json;

inline constexpr const char* kWalSchema = "sigflow.ir/wal/1";

// `request` = {"journal_dir": "...", "files": [{"path", "action": replace|add|delete,
//                                                "new_text" (for replace/add)}]}
// Refusals: `wal.no_files`, `wal.bad_action`, `wal.journal_unwritable`.
Json BeginWal(const Json& request);

// Applies every entry in the recorded order, backing up first.
// Refusals: `wal.not_open`, `wal.backup_failed`, `wal.write_failed`.
Json CommitWal(const Json& wal);

// Reads the journal back: the phase, the order, and what each file's state is.
Json InspectWal(const Json& wal);

// Decides what a restart should do.  `completed` when every entry was applied, `rollback`
// when some were and some were not (the backups are restored), `needs_attention` when the
// journal itself is unreadable.
// Refusals: `wal.no_journal`.
Json RecoverWal(const Json& wal);

}  // namespace sigflow::graph_edit
