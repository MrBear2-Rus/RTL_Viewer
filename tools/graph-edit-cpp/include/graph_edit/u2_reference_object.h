#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// U5.1: every drawn object can name itself.
//
// A canvas object is not just an id: an instance, a pin and a connection each need a
// reference the engine will still recognise after the next revision, plus the bit range
// they cover and what may be done to them (the registry's answer, not the UI's guess).
using Json = nlohmann::json;

inline constexpr const char* kObjectRefSchema = "sigflow.ir/object-ref/1";

// `kind` is one of: instance, pin, connection, port.
// `name` is the instance/port id, the connection id, or "<owner>.<pin>" for a pin.
// Refusals: `ref.unknown_object`, `ref.bad_kind`, `ref.ambiguous_name`.
Json BuildObjectReference(const Json& graph, const std::string& definition,
                          const std::string& kind, const std::string& name,
                          int revision = 0);

// The bit range an object covers, as a document (empty when it covers no bits).
Json ObjectBitRange(const Json& graph, const std::string& kind, const std::string& name);

}  // namespace sigflow::graph_edit
