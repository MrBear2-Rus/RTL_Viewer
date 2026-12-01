#pragma once

#include <string>

#include "nlohmann/json.hpp"
#include "graph_edit/project.h"

namespace sigflow::graph_edit {

bool BuildGraph(const ProjectSnapshot& snapshot, const std::string& netlist_json,
                nlohmann::json* graph, std::string* error);
nlohmann::json GraphView(const nlohmann::json& graph);
nlohmann::json GraphIssues(const nlohmann::json& graph);

}  // namespace sigflow::graph_edit
