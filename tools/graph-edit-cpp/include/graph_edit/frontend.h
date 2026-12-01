#pragma once

#include <chrono>
#include <functional>
#include <string>

#include "graph_edit/project.h"

namespace sigflow::graph_edit {

struct FrontendArtifacts {
    bool ok = false;
    std::string netlist_json;
    nlohmann::json source_ir = nlohmann::json::object();
    nlohmann::json semantic_ir = nlohmann::json::object();
    nlohmann::json diagnostics = nlohmann::json::array();
    std::string error;
};

// Runs the frozen, in-process frontend once and publishes lossless Source IR,
// imported typed syntax/Elaboration IR and the matching synthesis JSON. Timeout
// and cancellation prevent stale results from being published; the Yosys parser
// observes them cooperatively between source/pass stages.
FrontendArtifacts BuildFrontendArtifacts(
    const ProjectSnapshot& snapshot,
    const std::function<bool()>& cancelled = {},
    std::chrono::milliseconds timeout = std::chrono::milliseconds(120000));

}  // namespace sigflow::graph_edit
