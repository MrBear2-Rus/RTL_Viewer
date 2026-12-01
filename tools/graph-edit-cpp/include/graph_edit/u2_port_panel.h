#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit::u2 {

// What a port property panel shows, in one object, so the panel contains layout and nothing else.
//
// Three parts, because they answer three different questions:
//   * `facts`      -- what this port IS (name, direction, width, range, signed-ness, datatype,
//                     owning module, the instances that bind it);
//   * `bindings`   -- what it is CONNECTED to (parent port, parent signal, instance, expression,
//                     declared and actual width, drivers);
//   * `editability`-- which of the three fields may be changed right now, and when not, why not.
//                     The panel must be able to grey a field out with a reason instead of letting
//                     the user type something that the engine will refuse two steps later.
//
// Everything here is derived from data the engine already has: the graph document and the project's
// source texts. No second model of the design is introduced.
//
// `port_id` may be a port id (preferred) or a port name together with `module` (the source or
// elaboration name). `files` is {"path": "text"} exactly as the other write-back units take it.
nlohmann::json PortPanelModel(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& port_id, const std::string& module = {});

// What the panel should submit, given what the person changed.
//
// This was a run of `if`s inside the dialog until round 23, which meant the one decision the panel
// makes for itself -- which edit kind a set of changed fields means -- was the only part of the
// feature with no test. It is a pure function now: one kind per apply, chosen by the order below,
// because the engine plans one kind at a time and a bundled change could not be attributed when it
// is refused.
//
//   reconnect > name > direction > width > datatype > signed
//
// `state` carries the fields as the panel holds them: name, direction, width, datatype, signed,
// reconnect, and `facts` (the model's `facts` object) plus `declared_net_type` / `declared_signed`
// for the "unchanged" comparisons. Returns {"kind": ...} with the arguments, or {} when nothing
// changed.
nlohmann::json PortPanelChoice(const nlohmann::json& model, const nlohmann::json& state);

}  // namespace sigflow::graph_edit::u2
