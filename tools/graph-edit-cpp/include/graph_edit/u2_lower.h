#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U3.5: bringing memory lowering into the editable slice.
//
// The frozen pass list does not lower memories, so the editor's graph keeps `$mem*`
// cells that no edit can reason about.  This module asks the embedded engine for the
// same design with the memory passes applied and rebuilds the graph from that
// netlist: the graph the editor then holds has registers, a read mux and a write
// decoder instead of a memory cell, so it is editable.
//
// The lowering itself is Yosys' own (`memory_collect`/`memory_dff`/`memory_share`/
// `memory_map`), never a hand-rolled replacement: the product does not re-implement
// elaboration, and the report says so.
using Json = nlohmann::json;

inline constexpr const char* kLoweringSchema = "sigflow.ir/memory-lowering/1";

// Passes applied on top of the frozen list.  Exposed so the report and the docs name
// the same list.
Json LoweringPasses();

// Lowers every memory in the project and rebuilds the graph.
// Refusals: `lower.freeze_failed`, `lower.engine_failed`, `lower.no_memory`,
// `lower.graph_failed`.
Json LowerMemories(const std::string& config_path,
                   const std::string& work_directory = "");

// U3.5, second half: enable/reset recognition, in the same shape.
//
// `opt_dff` rewrites a plain `$dff` whose D input is a mux on an enable (or a reset)
// into `$dffe`/`$adffe`/`$sdff*`.  The rewritten graph is what the editor then holds,
// so an edit can talk about "enable" and "reset" instead of a mux cloud.
Json EnableResetPasses();

// Refusals: `enable.freeze_failed`, `enable.engine_failed`, `enable.no_register`,
// `enable.graph_failed`.
Json RecogniseEnableReset(const std::string& config_path,
                          const std::string& work_directory = "");

}  // namespace sigflow::graph_edit
