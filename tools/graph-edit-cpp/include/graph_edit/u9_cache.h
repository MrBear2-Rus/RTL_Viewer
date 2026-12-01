#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U9.6: the cache, and the publish gate.
//
// A cached result is only valid for the exact inputs that produced it, so the key binds
// five things: the configuration, the schema version, the tool version, the library
// version and the content digest.  A key that misses one of them is not a key - it would
// match a different question and return a confident wrong answer.
//
// Two more rules matter as much:
//   * **migration or drop, never silent reuse**: a schema or tool version change either
//     migrates the entry with a recorded rewrite, or drops it.  Reusing it because "it
//     looks similar" is how stale data survives a version bump;
//   * **an old async result must not overwrite a new draft**: publishing compares the
//     result's draft revision with the current one, and a stale result is refused.
using Json = nlohmann::json;

inline constexpr const char* kCacheSchema = "sigflow.ir/cache/1";

// Builds the key digest from the five bindings.
// Refusals: `cache.incomplete_key`.
Json CacheKeyOf(const Json& request);

// Stores an entry.  The entry's content digest must match its key, and the key must be
// complete.
// Refusals: `cache.incomplete_key`, `cache.digest_mismatch`, `cache.bad_cache`.
Json PutCacheEntry(const Json& cache, const Json& entry);

// Looks an entry up by the exact key.  A miss names which binding differed.
// Refusals: `cache.incomplete_key`, `cache.bad_cache`.
Json GetCacheEntry(const Json& cache, const Json& request);

// Migrates a cache to a target schema/tool/library version.  Entries that cannot be
// rewritten are dropped, and the report says how many of each.
// Refusals: `cache.bad_cache`.
Json MigrateCache(const Json& cache, const Json& target);

// Keeps at most `keep` entries (newest first) and drops the rest.
// Refusals: `cache.bad_cache`.
Json GcCache(const Json& cache, int keep);

// Publishes a result for a draft revision.  A result for another revision is refused.
// Refusals: `cache.stale_result`, `cache.no_revision`.
Json PublishResult(const Json& current, const Json& result);

}  // namespace sigflow::graph_edit
