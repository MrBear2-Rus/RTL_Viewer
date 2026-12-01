#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Running a reference pipeline with the embedded engine (the executable half of
// sg_pipeline.py, now in C++).
//
// The trick is that the frozen snapshot carries its pass list, so a reference
// analysis is the same snapshot plus the pipeline's passes: no second engine, no
// subprocess, and the editable graph is untouched because nothing is published.
using Json = nlohmann::json;

// Runs `pipeline` ("memory-lowering" | "enable-reset" | "fsm-recoding") over the
// project at `config_path` and returns the report from PipelineReport.  A refusal is
// a value: `pipeline.unknown_pipeline`, `pipeline.freeze_failed`,
// `pipeline.baseline_failed`, `pipeline.run_failed`.
Json RunReferencePipeline(const std::string& config_path,
                          const std::string& pipeline);

// Runs an arbitrary extra pass list over the project and reports the cell-count
// delta (the same honesty rules: only kinds that changed, `unchanged` when none did).
Json RunExtraPasses(const std::string& config_path,
                    const std::vector<std::string>& passes,
                    const std::string& label);

}  // namespace sigflow::graph_edit
