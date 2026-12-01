#pragma once

#include <string>

#include "nlohmann/json.hpp"

namespace sigflow::graph_edit {

// Intent postconditions on the *candidate* netlist (ported from the C++ side of
// sg_verify.postcondition_check): each operation must be visible in the elaborated
// graph, and the check must say what it saw when it is not.
using Json = nlohmann::json;

// Bit ids of one pin's connection, or an empty list when the pin is absent.
Json PinBits(const Json& graph, const std::string& owner, const std::string& pin);

// The `connect` postcondition: `owner.pin` carries exactly the bits of
// `src_owner.src_pin`.
Json CheckConnectApplied(const Json& graph, const std::string& owner,
                         const std::string& pin, const std::string& src_owner,
                         const std::string& src_pin);

// The `disconnect` postcondition: `owner.pin` carries no bits.
Json CheckDisconnectApplied(const Json& graph, const std::string& owner,
                            const std::string& pin);

// The `add_instance` postcondition: the instance exists in the definition.
Json CheckInstanceApplied(const Json& graph, const std::string& definition,
                          const std::string& instance,
                          const std::string& module = "");

// The `add_port` / `delete_port` postconditions.
Json CheckPortApplied(const Json& graph, const std::string& definition,
                      const std::string& port, bool present,
                      const std::string& direction = "", int width = 0);

}  // namespace sigflow::graph_edit
