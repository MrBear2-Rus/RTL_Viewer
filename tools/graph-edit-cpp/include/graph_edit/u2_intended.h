#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// The "intended change" proof for a placement (ported from sg_intended.py).
//
// Equivalence is the wrong proof for a placement that survives elaboration: what can
// be proved structurally - and is exactly what the user asked for - is that the
// candidate differs from the frozen design *only* by the declared addition:
//   * the declared instance exists with exactly the declared port bindings
//     (compared by the nets each declared name refers to, because a declared name may
//     be a net or a port, and an alias makes the netlist name differ);
//   * no pre-existing connection changed;
//   * no pre-existing net gained a driver (a second driver is the failure mode
//     "connections unchanged" alone would miss);
//   * every new connection belongs to the declared instance.
// It deliberately does not claim the resulting behaviour is the intended one: that is
// the user's declaration, and the report says so.
using Json = nlohmann::json;

inline constexpr const char* kIntendedSchema = "sigflow.ir/intended-change-proof/1";

// {owner.pin: [net names]} for one definition.
Json ConnectionSignature(const Json& graph, const std::string& definition);
// {net name: [driver owner names]} for one definition.
Json DriverSignature(const Json& graph, const std::string& definition);
// {pin: [net names]} for one instance, by name.
Json InstanceBindings(const Json& graph, const std::string& instance);

struct IntendedDeclaration {
    std::string instance;
    std::string module;
    Json bindings = Json::object();      // port -> declared net or port name
    Json added_modules = Json::array();
};

Json VerifyIntendedChange(const Json& base_graph, const Json& candidate_graph,
                          const IntendedDeclaration& declaration,
                          const std::string& parent = "");

}  // namespace sigflow::graph_edit
