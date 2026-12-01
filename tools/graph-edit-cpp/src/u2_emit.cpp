#include "graph_edit/u2_emit.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Refusal(const std::string& code, const std::string& message,
             const std::string& remedy = "") {
    Json refusal = {{"code", code}, {"message", message}};
    if (!remedy.empty()) refusal["remedy"] = remedy;
    return {{"ok", false}, {"refusal", refusal}};
}

bool IsSequentialRole(const Json& port) {
    const std::string role = port.value("role", "");
    return role == "clock" || role == "reset";
}

std::vector<std::string> InputsOf(const Json& ports) {
    std::vector<std::string> names;
    for (const auto& port : ports) {
        if (!port.is_object()) continue;
        if (port.value("direction", "") != "input") continue;
        names.push_back(port.value("name", ""));
    }
    return names;
}

std::vector<std::string> OutputsOf(const Json& ports) {
    std::vector<std::string> names;
    for (const auto& port : ports) {
        if (!port.is_object()) continue;
        if (port.value("direction", "") != "output") continue;
        names.push_back(port.value("name", ""));
    }
    return names;
}

// "00:0" -> {"bits":"00","value":"0"}
std::pair<std::string, std::string> SplitRow(const std::string& row) {
    const size_t colon = row.find(':');
    if (colon == std::string::npos) return {row, std::string()};
    return {row.substr(0, colon), row.substr(colon + 1)};
}

}  // namespace

Json EmitDefinition(const Json& definition, const Json& behaviour) {
    if (!definition.is_object()) {
        return Refusal("emit.invalid_definition", "the definition is not an object");
    }
    const std::string name = definition.value("name", "");
    if (name.empty()) {
        return Refusal("emit.unnamed_definition", "the definition has no name");
    }
    const Json ports = definition.value("ports", Json::array());
    if (!ports.is_array() || ports.empty()) {
        return Refusal("emit.no_ports", name + " declares no ports");
    }
    for (const auto& port : ports) {
        if (IsSequentialRole(port)) {
            return Refusal(
                "emit.sequential_unspecified_polarity",
                name + " has clock/reset port " + port.value("name", "") +
                    ", but the library declares no polarity; a sequential definition "
                    "is not emitted",
                "declare the clock edge and reset level in the library, then emit");
        }
    }
    const Json parameters = definition.value("parameters", Json::array());
    if (!behaviour.is_object() && !behaviour.is_null()) {
        return Refusal("emit.invalid_behaviour", "the behaviour block is not an object");
    }
    const Json table = behaviour.is_object()
                           ? behaviour.value("table", Json::array()) : Json::array();
    const Json expressions = behaviour.is_object()
                                 ? behaviour.value("expressions", Json::object())
                                 : Json::object();
    const std::vector<std::string> inputs = InputsOf(ports);
    const std::vector<std::string> outputs = OutputsOf(ports);
    if (inputs.empty() || outputs.empty()) {
        return Refusal("emit.incomplete_ports",
                       name + " needs at least one input and one output port");
    }

    std::string module;
    module += "// emitted from the component library: " + name + "\n";
    module += "module " + name;
    if (!parameters.empty()) {
        module += " #(\n";
        bool first = true;
        for (const auto& parameter : parameters) {
            if (!parameter.is_object()) continue;
            const std::string value = parameter.contains("default")
                                          ? Text(parameter["default"]) : "0";
            module += std::string(first ? "  " : ",\n") + "parameter " +
                      parameter.value("name", "") + " = " + value;
            first = false;
        }
        module += "\n)";
    }
    module += " (\n";
    bool first_port = true;
    for (const auto& port : ports) {
        if (!port.is_object()) continue;
        const Json type = port.value("type", Json::object());
        const int width = type.value("width", 1);
        const std::string width_param = type.value("width_param", "");
        std::string range;
        if (!width_param.empty()) range = "[" + width_param + "-1:0] ";
        else if (width > 1) range = "[" + std::to_string(width - 1) + ":0] ";
        module += std::string(first_port ? "  " : ",\n") + "  " +
                  port.value("direction", "input") + " " + range +
                  port.value("name", "");
        first_port = false;
    }
    module += "\n);\n";

    Json rows = Json::array();
    if (!table.empty()) {
        // One arm per row, in the library's order, so table and RTL line up.
        const std::string concatenation = [&inputs]() {
            if (inputs.size() == 1) return inputs.front();
            std::string joined = "{";
            for (size_t index = 0; index < inputs.size(); ++index) {
                if (index > 0) joined += ", ";
                joined += inputs[index];
            }
            return joined + "}";
        }();
        module += "  always @* begin\n    case (" + concatenation + ")\n";
        for (const auto& raw : table) {
            const auto row = SplitRow(Text(raw));
            const std::string width = std::to_string(row.first.size()) + "'b";
            module += "      " + width + row.first + ": " + outputs.front() + " = 1'b" +
                      (row.second.empty() ? "x" : row.second) + ";\n";
            rows.push_back({{"row", Text(raw)}, {"input", row.first},
                            {"output", row.second}});
        }
        module += "      default: " + outputs.front() + " = 1'bx;\n";
        module += "    endcase\n  end\n";
    } else if (expressions.is_object() && !expressions.empty()) {
        for (const auto& entry : expressions.items()) {
            module += "  assign " + entry.key() + " = " + Text(entry.value()) + ";\n";
        }
    } else {
        return Refusal("emit.no_behaviour",
                       name + " has neither a table nor expressions");
    }
    module += "endmodule\n";
    return {{"ok", true}, {"module", module}, {"module_name", name},
            {"ports", ports}, {"parameters", parameters}, {"rows", rows},
            {"semantics", table.empty() ? "expressions" : "table"},
            {"refusal", nullptr}};
}

Json EmitLibraryEntry(const Json& library, const std::string& name) {
    if (!library.is_object()) {
        return Refusal("emit.invalid_library", "the library is not an object");
    }
    const Json definitions = library.value("definitions", Json::array());
    for (const auto& definition : definitions) {
        if (!definition.is_object()) continue;
        if (definition.value("name", "") != name) continue;
        const Json behaviour = library.value("behaviour", Json::object());
        const Json entry = behaviour.is_object() && behaviour.contains(name)
                               ? behaviour[name] : Json(nullptr);
        return EmitDefinition(definition, entry);
    }
    return Refusal("emit.unknown_definition", "the library has no entry named " + name);
}

}  // namespace sigflow::graph_edit
