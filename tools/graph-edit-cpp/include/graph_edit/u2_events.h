#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U4.1: the transformation event model.
//
// An event records what a pass (or an edit) did, and *what the evidence for it is*.
// The product's rule is that an event may not claim more than its evidence: an event
// assembled from pass-json replay can say "this cell appeared" and cannot say which
// source bit it came from, while an edit's event can say which pins the user
// rewired.  Anything that cannot be justified is `unknown`, never invented.
using Json = nlohmann::json;

inline constexpr const char* kEventSchema = "sigflow.ir/transform-event/1";

// The twelve kinds, as the task book lists them.
Json EventKinds();
bool IsEventKind(const std::string& kind);

struct TransformEvent {
    std::string kind;                  // one of EventKinds()
    std::string pass;                  // the pass that ran, or "" for an edit
    std::string rule;                  // the rule that fired (pass family / intent kind)
    int revision = 0;
    std::string revision_id;           // the graph revision the event was observed at
    std::string config;                // the synthesis/config identity
    Json inputs = Json::array();       // object ids the event consumed
    Json outputs = Json::array();      // object ids the event produced
    Json bit_map = Json::array();      // [{"from":[bits],"to":[bits],"note":""}]
    std::string evidence_tier;         // pass_json | src_declared | src_located | unknown
    std::string evidence_detail;       // where the evidence came from
    std::string note;
};

// Structural validation: a kind from the list, an evidence tier, and no claim that
// outruns the tier (an `unknown` tier may not carry a bit map).
Json ValidateEvent(const TransformEvent& event);
Json MakeEvent(const TransformEvent& event);
std::string EventDigest(const Json& event);

// Events derived from a per-pass replay (u2_replay): one event per pass that changed
// the cell identity set.  The evidence is `pass_json`, so bit maps stay empty and the
// event says so.
Json EventsFromReplay(const Json& replay_report, int revision,
                      const std::string& revision_id, const std::string& config);

// Events derived from a draft's applied operations: the intent is the user's
// declaration, so the evidence tier is `src_declared`, and a connect contributes the
// bit map the effect recorded.
Json EventsFromDraft(const Json& draft, const std::string& revision_id,
                     const std::string& config);

// A digest over an event list: two runs that produced the same events agree.
std::string EventsDigest(const Json& events);

}  // namespace sigflow::graph_edit
