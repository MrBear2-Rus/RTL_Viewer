#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

inline constexpr const char* kDraftSchema = "sigflow.sgraph-draft/1";

// Undo/redo snapshots are immutable once recorded, so they are shared rather than
// owned: a draft copy (every edit makes one) used to duplicate two whole graphs per
// recorded operation, which made an edit cost grow with the length of its history.
struct DraftHistoryRecord {
    nlohmann::json operation = nlohmann::json::object();
    std::shared_ptr<const nlohmann::json> graph_before;
    std::shared_ptr<const nlohmann::json> graph_after;
};

struct DraftModel {
    nlohmann::json base_graph = nlohmann::json::object();
    nlohmann::json graph = nlohmann::json::object();
    // A shared, immutable snapshot of `graph`. An operation needs the state it starts
    // from for its inverse hash and for undo; when the previous operation already
    // recorded that exact state, the snapshot is handed over instead of copied again.
    // Cleared whenever the graph changes by any other route (undo, redo, discard).
    std::shared_ptr<const nlohmann::json> graph_snapshot;
    nlohmann::json ops = nlohmann::json::array();
    nlohmann::json redo = nlohmann::json::array();
    nlohmann::json issues = nlohmann::json::array();
    std::vector<DraftHistoryRecord> history;
    std::vector<DraftHistoryRecord> redo_history;
    std::uint64_t revision = 0;
    std::uint64_t op_seq = 0;
};

void InitDraft(DraftModel* draft, const nlohmann::json& base_graph);
bool ApplyIntent(DraftModel* draft, const nlohmann::json& intent,
                 std::string* error);
bool ApplyComposite(DraftModel* draft, const nlohmann::json& intents,
                    std::string* error);
// Rebuilds the draft's graph by replaying its first `op_count` operations on top of the
// frozen base graph. Undo, redo and a failed publish all need "the state as of n operations",
// and replaying it is cheaper than keeping a copy of the whole graph after every edit: one
// copy of the base (about 49 ms on a real design) and one pass over the operations, both paid
// only when someone actually steps back.
bool RewindDraft(DraftModel* draft, std::size_t op_count, std::string* error);

bool UndoDraft(DraftModel* draft, std::string* error);
bool RedoDraft(DraftModel* draft, std::string* error);
void DiscardDraft(DraftModel* draft);
// Identity of a draft: base version plus ordered operations. Cheap, because it
// never materialises the graph or the view.
std::string DraftId(const DraftModel& draft);
// The draft document. `include_graph` is false for callers that already carry the
// graph and the view beside it: building them again copied a large graph and
// rebuilt its projection for nothing.
nlohmann::json DraftState(const DraftModel& draft, bool include_graph = true);

}  // namespace sigflow::graph_edit
