#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

inline constexpr const char* kLayoutSchema = "sigflow.sgraph-layout/1";
nlohmann::json ComputeLayout(const nlohmann::json& graph,
                             const nlohmann::json& previous = nlohmann::json::object());
bool MoveLayoutNode(nlohmann::json* layout, const std::string& definition_id,
                    const std::string& node_id, double x, double y,
                    std::string* error);

}  // namespace sigflow::graph_edit
