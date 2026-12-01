#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U8.7: negative acceptance.
//
// A verifier that always says "fine" passes every positive test.  This module mutates the
// design the way a bug would - wrong operator, swapped branch, a difference that only
// shows on one input, the other output - and then demands that the check either
// **refutes** the mutation (with a counterexample) or **conservatively refuses** it
// (Unsupported because the model does not cover it).  A single "Proved" for a mutation is a
// failing test, not a pass.
//
// The unmutated design is run too, as the control: if the control is refuted, the harness is
// broken and every other result is meaningless.
using Json = nlohmann::json;

inline constexpr const char* kNegativeSchema = "sigflow.ir/negative-acceptance/1";

// The mutation families, with what each one needs to be caught.
Json NegativeMutations();

// Runs every mutation against `expected` (the reference design).
// Refusals: `negative.bad_design`.
Json RunNegativeAcceptance(const Json& expected, const Json& options = Json::object());

}  // namespace sigflow::graph_edit
