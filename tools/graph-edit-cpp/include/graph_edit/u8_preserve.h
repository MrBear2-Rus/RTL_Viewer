#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.3: combination and the preserve domain.
//
// For a small definition the whole function can be enumerated, which is a complete proof
// over that domain rather than a sample.  Two questions are answered with it:
//   * does the candidate compute the **expected** design inside the authorised domain?
//   * does it leave everything **outside** that domain as the old design did?
//
// The second question is the one people skip, and it is where collateral damage hides.  A
// change is allowed to alter what the user authorised, and it is allowed to alter what
// **depends** on that (a constant folding downstream is not a bug) - but only along the
// cone of the authorised objects.  Anything else must be unchanged, and a change there is
// a violation, not a "side effect".
using Json = nlohmann::json;

inline constexpr const char* kPreserveSchema = "sigflow.ir/preserve-domain/1";

// The truth table of a definition over its input ports (at most 8 inputs: 256 rows).
// Refusals: `preserve.too_many_inputs`, `preserve.unsupported_cell`,
// `preserve.no_outputs`, `preserve.unknown_definition`.
Json EnumerateFunction(const Json& graph, const std::string& definition,
                       const std::vector<std::string>& only_outputs = {});

// `authorized` = {"outputs": ["y"], "cells": ["k1"]}.
// The answer separates: intended changes (inside the domain), propagated changes (in the
// cone of the domain) and violations (outside both).
// Refusals: `preserve.bad_request`, `preserve.mismatched_outputs`.
Json CheckPreserveDomain(const Json& old_graph, const Json& new_graph,
                         const Json& authorized, const std::string& definition);

}  // namespace sigflow::graph_edit
