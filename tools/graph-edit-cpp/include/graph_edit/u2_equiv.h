#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Equivalence by miter and SAT, in-process (the C++ replacement for the Python
// `equiv_*` orchestration).
//
// The base project and the candidate sources are placed in one temporary project
// with the top module renamed on each side (`gold` / `gate`), a wrapper `miter`
// asserts every output pair equal, and the frozen frontend is asked to prove those
// assertions with `sat -verify -prove-asserts`.  A proof is only reported as proved
// when the engine says so; anything else is a refusal with the engine's own words.
using Json = nlohmann::json;

inline constexpr const char* kEquivalenceSchema = "sigflow.ir/equivalence/1";

struct CandidateSource {
    std::string name;    // file name inside the project
    std::string text;    // file contents
};

// `candidate` replaces the base's source files (same names).  Returns
// {"ok":true,"equivalent":true|false,...} or {"ok":false,"refusal":{...}}.
Json ProveEquivalent(const std::string& config_path,
                     const std::vector<CandidateSource>& candidate,
                     const std::string& work_directory = "");

}  // namespace sigflow::graph_edit
