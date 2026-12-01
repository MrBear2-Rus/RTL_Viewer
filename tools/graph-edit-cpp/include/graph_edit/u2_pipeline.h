#pragma once

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Reference pipelines for memory lowering, enable/reset recognition and FSM
// recoding (the engine-independent half of sg_pipeline.py).
//
// The frozen pass list never runs these transformations, so the editable graph keeps
// memories as `$mem*` cells and registers as plain `$dff`.  A reference pipeline is
// an *analysis*: it says which pipeline ran, what each cell count was before and
// after, and that the snapshot is untouched - a count that did not change is
// reported as unchanged, never dressed up as a win.
using Json = nlohmann::json;

inline constexpr const char* kPipelineSchema = "sigflow.ir/reference-pipeline/1";

// "memory-lowering" | "enable-reset" | "fsm-recoding" -> the extra passes, or
// {"ok":false,"refusal":{"code":"pipeline.unknown_pipeline"}}.
Json PipelinePasses(const std::string& name);

// The names of the reference pipelines, sorted.
Json PipelineNames();

// The Yosys script for one pipeline: read_verilog (with -D/-I), hierarchy, the
// `proc` prologue, the pipeline's own passes and write_json.
std::string PipelineScript(const std::vector<std::string>& files,
                           const std::string& top,
                           const std::vector<std::string>& macros,
                           const std::vector<std::string>& include_dirs,
                           const std::vector<std::string>& passes,
                           const std::string& output);

// {cell type: count} over a Yosys JSON netlist.
Json CellCounts(const Json& netlist);
Json CellCountsFromText(const std::string& netlist_text);

// {"<type>.<pin>": count} for sequential cells (`$d*`), a proxy for "recognised".
Json DffPortCounts(const std::string& netlist_text);

// The report: before/after counts, the kinds that actually changed, and the note
// that the frozen pass list and the editable graph are unchanged.
Json PipelineReport(const std::string& label, const Json& before, const Json& after,
                    const std::string& log_tail);

}  // namespace sigflow::graph_edit
