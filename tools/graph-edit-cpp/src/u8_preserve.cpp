#include "graph_edit/u8_preserve.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kPreserveSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

const Json* FindDef(const Json& graph, const std::string& key) {
    if (!graph.contains("defs") || !graph["defs"].is_array()) return nullptr;
    for (const auto& item : graph["defs"]) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

const Json* FindRow(const Json& graph, const char* table, const std::string& key) {
    static const Json kEmpty = Json::array();
    const Json& rows = graph.contains(table) ? graph.at(table) : kEmpty;
    for (const auto& item : rows) {
        if (!item.is_object()) continue;
        if (item.value("id", "") == key || item.value("name", "") == key) return &item;
    }
    return nullptr;
}

Json NetsOf(const Json& connection) {
    Json nets = Json::array();
    if (!connection.is_object()) return nets;
    for (const char* key : {"net_ids", "bits"}) {
        const auto found = connection.find(key);
        if (found == connection.end() || !found->is_array()) continue;
        for (const auto& item : *found) nets.push_back(item);
        if (!nets.empty()) break;
    }
    return nets;
}

// The bits of one connection, as net ids.
std::vector<std::string> PinsOf(const Json& graph, const std::string& def_id,
                                const std::string& owner, const std::string& pin) {
    std::vector<std::string> result;
    for (const auto& connection : graph.value("connections", Json::array())) {
        if (!connection.is_object()) continue;
        if (connection.value("parent", "") != def_id) continue;
        if (connection.value("owner", "") != owner) continue;
        if (!pin.empty() && connection.value("pin", "") != pin) continue;
        for (const auto& net : NetsOf(connection)) result.push_back(Text(net));
    }
    return result;
}

// Evaluate one assignment.  Only the small combinational subset is supported, and an
// unsupported cell is a refusal rather than a silent "assume true".
bool Evaluate(const Json& graph, const std::string& def_id, const std::string& owner,
              const std::map<std::string, int>& values, int* result, std::string* error);

bool CellValue(const Json& graph, const std::string& def_id, const Json& cell,
               const std::map<std::string, int>& values, int* result, std::string* error) {
    const std::string type = cell.value("cell_type", "");
    const std::string id = cell.value("id", "");
    auto bit = [&](const char* pin) -> int {
        const std::vector<std::string> nets = PinsOf(graph, def_id, id, pin);
        if (nets.empty()) return 0;
        const auto found = values.find(nets.front());
        return found == values.end() ? 0 : found->second;
    };
    if (type == "$and") { *result = bit("A") & bit("B"); return true; }
    if (type == "$or") { *result = bit("A") | bit("B"); return true; }
    if (type == "$xor") { *result = bit("A") ^ bit("B"); return true; }
    if (type == "$not") { *result = bit("A") ? 0 : 1; return true; }
    if (type == "$mux") { *result = bit("S") ? bit("B") : bit("A"); return true; }
    if (error) *error = "the cell type '" + type + "' is not in the enumerable subset";
    return false;
}

bool Evaluate(const Json& graph, const std::string& def_id, const std::string& owner,
              const std::map<std::string, int>& values, int* result, std::string* error) {
    // A port's value is whatever its net holds; a cell is computed from its inputs.
    if (const Json* port = FindRow(graph, "ports", owner)) {
        const std::vector<std::string> nets =
            PinsOf(graph, def_id, port->value("id", ""), "");
        if (nets.empty()) return true;
        const auto found = values.find(nets.front());
        *result = found == values.end() ? 0 : found->second;
        return true;
    }
    if (const Json* cell = FindRow(graph, "cells", owner)) {
        return CellValue(graph, def_id, *cell, values, result, error);
    }
    return true;
}

}  // namespace

Json EnumerateFunction(const Json& graph, const std::string& definition,
                       const std::vector<std::string>& only_outputs) {
    const Json* def = FindDef(graph, definition);
    if (def == nullptr) {
        return Refusal("preserve.unknown_definition",
                       "no definition named " + definition);
    }
    const std::string def_id = def->value("id", "");

    // Inputs and outputs, from the definition's ports.
    std::vector<std::string> inputs;
    std::vector<std::string> outputs;
    for (const auto& id : def->value("ports", Json::array())) {
        if (!id.is_string()) continue;
        const Json* port = FindRow(graph, "ports", id.get<std::string>());
        if (port == nullptr) continue;
        const std::string direction = port->value("direction", "");
        if (direction == "input") inputs.push_back(port->value("id", ""));
        else if (direction == "output") outputs.push_back(port->value("id", ""));
    }
    if (!only_outputs.empty()) {
        std::vector<std::string> filtered;
        for (const auto& wanted : only_outputs) {
            for (const auto& id : outputs) {
                const Json* port = FindRow(graph, "ports", id);
                if (port != nullptr && port->value("name", "") == wanted) filtered.push_back(id);
            }
        }
        if (!filtered.empty()) outputs = filtered;
    }
    if (outputs.empty()) {
        return Refusal("preserve.no_outputs", "the definition has no output ports");
    }
    if (inputs.size() > 8) {
        return Refusal("preserve.too_many_inputs",
                       "enumeration is limited to 8 input ports (256 assignments); this "
                       "definition has " + std::to_string(inputs.size()));
    }

    Json rows = Json::array();
    const int assignments = 1 << static_cast<int>(inputs.size());
    for (int index = 0; index < assignments; ++index) {
        std::map<std::string, int> values;
        for (std::size_t bit = 0; bit < inputs.size(); ++bit) {
            const std::vector<std::string> nets = PinsOf(graph, def_id, inputs[bit], "");
            const int value = (index >> bit) & 1;
            for (const auto& net : nets) values[net] = value;
        }
        // Cells first: their outputs fill the internal nets the outputs read.  A small
        // fixed-point over the cell list is enough for a definition of this size, and a
        // cell whose inputs are still unknown keeps its inputs at 0 rather than guessing.
        const Json cells = graph.value("cells", Json::array());
        for (std::size_t pass = 0; pass <= cells.size(); ++pass) {
            bool progressed = false;
            for (const auto& cell : cells) {
                if (!cell.is_object()) continue;
                int value = 0;
                std::string error;
                if (!CellValue(graph, def_id, cell, values, &value, &error)) {
                    return Refusal("preserve.unsupported_cell", error);
                }
                for (const char* pin : {"Y", "Q"}) {
                    for (const auto& net : PinsOf(graph, def_id, cell.value("id", ""), pin)) {
                        if (values[net] != value) progressed = true;
                        values[net] = value;
                    }
                }
            }
            if (!progressed) break;
        }
        Json row = Json::array();
        for (const auto& output : outputs) {
            const std::vector<std::string> nets = PinsOf(graph, def_id, output, "");
            const int value = nets.empty() ? 0
                                           : (values.count(nets.front()) ? values[nets.front()]
                                                                         : 0);
            row.push_back(value);
        }
        rows.push_back(row);
    }
    Json output_list = Json::array();
    for (const auto& id : outputs) output_list.push_back(id);
    return {{"schema", kPreserveSchema},
            {"ok", true},
            {"definition", def->value("name", "")},
            {"inputs", inputs.size()},
            {"assignments", assignments},
            {"outputs", output_list},
            {"rows", rows},
            {"note", "an exhaustive table over the whole input domain, not a sample"}};
}

Json CheckPreserveDomain(const Json& old_graph, const Json& new_graph,
                         const Json& authorized, const std::string& definition) {
    if (!authorized.is_object()) {
        return Refusal("preserve.bad_request",
                       "the authorised domain must be an object with outputs/cells");
    }
    const Json old_table = EnumerateFunction(old_graph, definition);
    if (!old_table.value("ok", false)) return old_table;
    const Json new_table = EnumerateFunction(new_graph, definition);
    if (!new_table.value("ok", false)) return new_table;
    if (old_table["rows"].size() != new_table["rows"].size()) {
        return Refusal("preserve.mismatched_outputs",
                       "the two designs have a different number of assignments (the "
                       "interface changed)");
    }

    // Which outputs may change: the authorised ones, plus everything downstream of them.
    std::set<std::string> authorised_outputs;
    for (const auto& item : authorized.value("outputs", Json::array())) {
        if (item.is_string()) authorised_outputs.insert(item.get<std::string>());
    }
    const Json* def = FindDef(old_graph, definition);
    const std::string def_id = def == nullptr ? std::string() : def->value("id", "");
    // The cone: any output reachable from an authorised cell through nets.
    std::set<std::string> cone_nets;
    for (const auto& cell : authorized.value("cells", Json::array())) {
        if (!cell.is_string()) continue;
        for (const char* pin : {"Y", "Q"}) {
            for (const auto& net : PinsOf(old_graph, def_id, cell.get<std::string>(), pin)) {
                cone_nets.insert(net);
            }
        }
    }
    // Propagate: a cell whose inputs intersect the cone joins it.
    bool grew = true;
    while (grew) {
        grew = false;
        for (const auto& cell : old_graph.value("cells", Json::array())) {
            if (!cell.is_object()) continue;
            const std::string id = cell.value("id", "");
            bool touches = false;
            for (const char* pin : {"A", "B", "S"}) {
                for (const auto& net : PinsOf(old_graph, def_id, id, pin)) {
                    if (cone_nets.count(net)) touches = true;
                }
            }
            if (!touches) continue;
            for (const char* pin : {"Y", "Q"}) {
                for (const auto& net : PinsOf(old_graph, def_id, id, pin)) {
                    if (cone_nets.insert(net).second) grew = true;
                }
            }
        }
    }

    Json mismatch = Json::array();
    Json intended = Json::array();
    Json propagated = Json::array();
    Json violations = Json::array();
    const Json outputs = old_table["outputs"];
    for (std::size_t column = 0; column < outputs.size(); ++column) {
        const std::string output_id = outputs[column].get<std::string>();
        const Json* port = FindRow(old_graph, "ports", output_id);
        const std::string name = port == nullptr ? output_id : port->value("name", "");
        bool differs = false;
        for (std::size_t row = 0; row < old_table["rows"].size(); ++row) {
            if (old_table["rows"][row][column] != new_table["rows"][row][column]) {
                differs = true;
                mismatch.push_back({{"output", name}, {"assignment", static_cast<int>(row)},
                                    {"old", old_table["rows"][row][column]},
                                    {"new", new_table["rows"][row][column]}});
                break;
            }
        }
        if (!differs) continue;
        if (authorised_outputs.count(name)) {
            intended.push_back(name);
            continue;
        }
        // Is this output fed by the cone? Then the change is a legal propagation.
        bool fed_by_cone = false;
        for (const auto& net : PinsOf(old_graph, def_id, output_id, "")) {
            if (cone_nets.count(net)) fed_by_cone = true;
        }
        if (fed_by_cone) propagated.push_back(name);
        else violations.push_back(name);
    }

    const bool ok = violations.empty();
    return {{"schema", kPreserveSchema},
            {"ok", ok},
            {"preserved", ok},
            {"intended_changes", intended},
            {"propagated_changes", propagated},
            {"violations", violations},
            {"examples", mismatch},
            {"counts", {{"intended", intended.size()},
                        {"propagated", propagated.size()},
                        {"violations", violations.size()}}},
            {"note", ok ? "every change is either authorised or downstream of an authorised "
                          "object; nothing outside the domain moved"
                        : "an output outside the authorised domain and its cone changed, "
                          "which is collateral damage"}};
}

}  // namespace sigflow::graph_edit
