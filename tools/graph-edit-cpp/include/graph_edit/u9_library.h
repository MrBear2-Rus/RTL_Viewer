#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.8: library and clipboard persistence.
//
// A component library outlives the session that wrote it, so it has the problems a file has:
// a schema that changes, an index that drifts, a bundle that travels to another machine, and
// two windows that write at once.  Each of those has one correct answer here:
//   * a schema change **migrates** the entries and records it; a schema newer than the code
//     is refused rather than partially understood;
//   * the index is **rebuilt** from the entries, never trusted;
//   * a bundle carries its digests, and an import with a colliding id is resolved
//     explicitly (`keep_both` gives the newcomer a new id, `refuse` stops);
//   * a clipboard entry whose library entry changed is **stale** and says so;
//   * two writers from the same base revision **conflict**, and the conflict is reported -
//     silently keeping the last writer is how one window loses an edit.
using Json = nlohmann::json;

inline constexpr const char* kLibraryStoreSchema = "sigflow.ir/library/1";
inline constexpr const char* kCurrentLibraryVersion = "2";

// The schema and its migration steps.
Json LibrarySchema();

// Adds or replaces an entry.  The entry's content digest must match its content.
// Refusals: `library.bad_entry`, `library.digest_mismatch`, `library.schema_too_new`.
Json PutLibraryEntry(const Json& library, const Json& entry);

// Migrates a library to a target schema version.
// Refusals: `library.schema_too_new`, `library.bad_library`.
Json MigrateLibrary(const Json& library, const std::string& target);

// Rebuilds the index from the entries.
// Refusals: `library.bad_library`.
Json RebuildIndex(const Json& library);

// Packages the entries into a shareable bundle carrying their digests.
// Refusals: `library.bad_library`, `library.empty_selection`.
Json PackageLibrary(const Json& library, const Json& selection);

// Imports a bundle.  `on_conflict` is `keep_both` (default) or `refuse`.
// Refusals: `library.bad_bundle`, `library.digest_mismatch`, `library.conflict`.
Json ImportLibrary(const Json& library, const Json& bundle, const std::string& on_conflict);

// Refreshes a clipboard against the library: an entry that changed or disappeared is stale.
// Refusals: `library.bad_clipboard`.
Json RefreshClipboard(const Json& clipboard, const Json& library);

// Resolves two writes from the same base revision.  A conflict is reported, not decided.
// Refusals: `library.conflict`, `library.bad_library`.
Json ResolveWriteConflict(const Json& mine, const Json& theirs);

}  // namespace sigflow::graph_edit
