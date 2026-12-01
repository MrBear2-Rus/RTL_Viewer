// Everything the Port Inspector shows about one port, assembled from the frozen graph.
//
// This is a read-only query on purpose: the panel, the validation before an edit, and the
// write-back all need the same facts, and a second model of them would drift. It never
// guesses -- a fact the IR does not carry (signedness, a datatype string) is reported as not
// represented rather than derived from a hope.
#ifndef GRAPH_EDIT_U2_PORT_FACTS_H
#define GRAPH_EDIT_U2_PORT_FACTS_H

#include <string>
#include <vector>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

// One place the port's bits are bound: an instance pin in a parent definition, or the port's
// own connection inside its definition.
struct PortBindingFacts {
    std::string kind;         // "port" (the port's own connection) or "instance"
    std::string owner_id;     // connection owner (port id or instance id)
    std::string owner_name;   // port name or instance name
    std::string owner_ref;    // instance module_ref, empty for a port
    std::string pin;          // pin name on that owner
    std::string direction;    // input / output / inout / unknown
    std::string expression;   // the connection's own expression, if the IR recorded one
    int declared_width = 0;   // width of the declared range on the connection
    int actual_width = 0;     // how many bits the connection actually carries
    bool width_matches = false;
    std::vector<std::string> net_ids;
    std::vector<std::string> net_names;
    // Where the value comes from: the driver connection(s) on the same nets.
    std::vector<std::string> drivers;
};

struct PortFacts {
    bool ok = false;
    std::string error;

    std::string port_id;
    std::string name;
    std::string direction;   // input / output / inout / unknown
    std::string module_id;
    std::string module_name;

    int width = 0;
    int msb = 0;
    int lsb = 0;
    bool ascending = false;
    bool is_reg = false;

    // Whether the IR carries the attribute the panel would show. Signedness has no field in
    // the graph at all, and there is no datatype string either: saying so is the honest
    // answer, and the panel shows "not represented" instead of inventing a value.
    bool signed_represented = false;
    bool datatype_represented = false;
    std::string datatype;   // "wire" / "reg" when it can be derived, otherwise empty

    // Where the declaration sits in the source, as the IR recorded it (the identifier span).
    std::string file;
    int declaration_line = 0;
    int declaration_column = 0;
    int declaration_start = -1;
    int declaration_end = -1;
    bool declaration_located = false;
    bool declaration_ambiguous = false;

    std::vector<std::string> instance_ids;      // instances of this module
    std::vector<std::string> instance_names;
    std::vector<PortBindingFacts> bindings;
    std::vector<std::string> diagnostics;       // width mismatch, unconnected, and so on
};

// Looks one port up by module and port name. `files` ({"path": "text"}) is optional and is
// only used for facts the IR cannot carry; passing an empty object is always valid.
PortFacts InspectPort(const nlohmann::json& graph, const nlohmann::json& files,
                      const std::string& module_name, const std::string& port_name);

// The same facts as a JSON document, which is what the panel and the CLI hand over.
nlohmann::json PortFactsToJson(const PortFacts& facts);

}  // namespace sigflow::graph_edit::u2

#endif  // GRAPH_EDIT_U2_PORT_FACTS_H
