#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.8: component and fragment proofs.
//
// A library template claims an interface; the RTL that was emitted claims one too.  A
// fragment claims a boundary; the definition it came from has one.  A paste claims to bring
// objects over without wiring them to the originals.  Each of those claims can be wrong in
// ways that look fine in a screenshot, so each is checked against the artefact rather than
// against the intention:
//   * a **missing external port** (the RTL silently dropped one);
//   * a **same-name mis-binding** (a port was matched by name to a different net);
//   * a **missing state or initial value**;
//   * a **missing model** (a cell nobody can evaluate);
//   * a **stale source id** (a copy that still points at the original).
using Json = nlohmann::json;

inline constexpr const char* kComponentProofSchema = "sigflow.ir/component-proof/1";

// The template's declared ports must be exactly the ports the emitted RTL declares.
// Refusals: `component.missing_port`, `component.extra_port`, `component.direction_mismatch`.
Json CheckTemplateMatchesEmission(const Json& templateEntry, const std::string& rtlText);

// The fragment's ports must cover every boundary net of the definition, and must not be
// matched by name alone.
// Refusals: `component.missing_boundary`, `component.name_collision`,
// `component.missing_model`, `component.missing_initial_state`.
Json CheckFragmentBoundary(const Json& fragment, const Json& graph);

// After a paste: internal nets are shared between the copies, boundary pins are open, and no
// copy still points at the original.
// Refusals: `component.boundary_wired_by_name`, `component.stale_id`,
// `component.internal_net_not_shared`.
Json CheckPasteBehaviour(const Json& before, const Json& after, const Json& plan);

}  // namespace sigflow::graph_edit
