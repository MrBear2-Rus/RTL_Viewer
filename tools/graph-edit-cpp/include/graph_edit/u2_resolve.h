#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Provenance candidate resolution (ported from sg_provenance.resolve).
//
// The answer is one of four states, and the product only says "unique" when the
// evidence actually is:
//   * `unique`   - exactly one candidate, and its best evidence is authoritative or
//                  a single declared/located source span;
//   * `multiple` - two or more candidates, or two relations of the same best tier;
//   * `unknown`  - a candidate exists but carries no usable evidence;
//   * `stale`    - the object was recorded at a different revision/config than the
//                  query asks about.
// A downgrade code explains every non-unique answer, so a UI can show *why* instead
// of pretending the relation is known.
using Json = nlohmann::json;

struct ResolveQuery {
    std::string kind;          // "" matches every kind
    std::string id;            // exact id, or
    std::string name;          // exact name (with `kind` to disambiguate)
    std::string revision;      // when non-empty, a mismatch is `stale`
    std::string config;        // when non-empty, a mismatch is `stale`
};

Json ResolveProvenance(const Json& objects, const ResolveQuery& query);

// The evidence tiers, best first.  Exposed so callers can compare against the same
// order the resolver uses.
Json EvidenceTiers();

}  // namespace sigflow::graph_edit
