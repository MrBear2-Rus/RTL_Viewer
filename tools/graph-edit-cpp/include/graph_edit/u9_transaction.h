#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.1: one write path.
//
// Every effect on source files - a candidate write, an undo, a redo, a multi-file change -
// goes through this transaction service.  There is no second writer, and the reason is that
// a second writer is where "the file changed under me" bugs live.
//
// Before the first byte is replaced, five digests are checked:
//   * `disk`      - the file on disk is still what the buffer was loaded from;
//   * `buffer`    - the in-memory text the candidate was computed against;
//   * `config`    - the project configuration;
//   * `candidate` - the candidate itself;
//   * `proof`     - the proof manifest still validates against the current inputs.
// Any mismatch refuses the transaction; nothing is written "and then checked".
//
// The transaction is two-phase: stage collects the intended changes and their backups,
// commit performs them, and an undo record can put the previous bytes back.
using Json = nlohmann::json;

inline constexpr const char* kTransactionSchema = "sigflow.ir/transaction/1";

// `request` = {"candidate": {...}, "proof": {...}, "config": {...},
//              "buffers": [{"path", "text", "disk_digest"}],
//              "files": [{"path", "content_digest"}]}
// Refusals: `txn.disk_changed`, `txn.buffer_changed`, `txn.config_changed`,
// `txn.candidate_missing`, `txn.proof_invalid`, `txn.no_files`.
Json BeginTransaction(const Json& request);

// Adds one file change.  The path must be one the candidate declared.
// Refusals: `txn.path_not_in_candidate`, `txn.empty_change`, `txn.already_staged`.
Json StageChange(const Json& transaction, const std::string& path,
                 const std::string& new_text);

// Performs the staged changes and returns the undo record.
// Refusals: `txn.nothing_staged`, `txn.write_failed`, `txn.disk_changed`.
Json CommitTransaction(const Json& transaction);

// Give the transaction up.  Writes nothing, and says so.
Json AbortTransaction(const Json& transaction);

// Puts the previous bytes back using the undo record commit produced.
// Refusals: `txn.no_undo`, `txn.undo_conflict` (a file changed since the commit).
Json UndoTransaction(const Json& undo_record);

}  // namespace sigflow::graph_edit
