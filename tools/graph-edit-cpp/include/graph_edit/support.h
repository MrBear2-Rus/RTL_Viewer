#pragma once

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Operation support matrix frozen by M0 (docs/single-graph/M0_CPP_ENGINE_CONTRACT.md).
// The C++ core must never widen a level on its own: tests compare this table with
// `python tools/graph-edit/sg_cli.py support`.
nlohmann::json SupportMatrix();

// Candidate strategy order, frozen from sg_candidate.STRATEGY_ORDER.
nlohmann::json StrategyOrder();

// Verification status vocabulary, frozen from sg_verify.STATUSES. The order is
// the worst-to-best reporting order used to fold check results into `overall`.
nlohmann::json VerifyStatuses();

// {"ok": true, "matrix": ..., "strategies": [...], "statuses": [...]}
nlohmann::json SupportResponse();

}  // namespace sigflow::graph_edit
