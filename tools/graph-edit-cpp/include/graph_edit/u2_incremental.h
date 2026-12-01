#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Incremental invalidation for the C++ path (ported from the classify half of
// sg_incremental.py).
//
// The layer is deliberately conservative: it decides what may be *reused*, and it
// never claims a narrower update equals a full rebuild.  The four decisions are
//   * `noop`         - nothing changed; reuse the graph, the verification and the
//                      layout;
//   * `layout_only`  - only the layout revision changed; reuse the graph and the
//                      verification (nothing semantic moved);
//   * `source_local` - the changed definitions are provably outside the hierarchy
//                      reachable from `top`; the layout is reused, the graph and the
//                      verification are NOT, and a differential run is requested;
//   * `full`         - anything else (a changed reachable definition, a new or
//                      removed file, a different top, synthesis id or pass list).
using Json = nlohmann::json;

// One canonical dependency record.  Records carry no timestamps, so the same inputs
// produce the same bytes and the same digest.
struct IncrementalRecord {
    std::string snapshot_id;
    std::string config_sha;
    std::string synth_id;
    std::string top;
    Json passes = Json::array();
    Json files = Json::object();          // name -> sha256
    Json definitions = Json::object();    // definition name -> digest
    Json reachable = Json::array();       // definition names reachable from top
    std::string layout_revision;
    std::string verified_candidate;
    std::string provenance;
};

Json BuildRecord(const IncrementalRecord& record);
std::string RecordDigest(const Json& document);

// `previous` may be null/absent: then the answer is `full`.
Json ClassifyIncremental(const Json& previous, const Json& current);

}  // namespace sigflow::graph_edit
