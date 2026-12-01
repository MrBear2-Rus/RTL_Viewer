#include "graph_edit/u2_port_panel.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_port_decl.h"
#include "graph_edit/u2_port_edit.h"
#include "graph_edit/u2_port_facts.h"

namespace sigflow::graph_edit::u2 {
namespace {

nlohmann::json Table(const nlohmann::json& graph, const char* name) {
    static const nlohmann::json empty = nlohmann::json::array();
    const auto found = graph.find(name);
    return found != graph.end() && found->is_array() ? *found : empty;
}

std::string Text(const nlohmann::json& object, const char* field) {
    const auto found = object.find(field);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

// The definition that owns this port, as {id, name, file}.
nlohmann::json OwnerOf(const nlohmann::json& graph, const std::string& port_id) {
    for (const auto& definition : Table(graph, "defs")) {
        if (!definition.is_object()) continue;
        for (const auto& id : definition.value("ports", nlohmann::json::array()))
            if (id.is_string() && id.get<std::string>() == port_id)
                return {{"id", definition.value("id", std::string{})},
                        {"name", definition.value("name", std::string{})},
                        {"file", definition.value("file", std::string{})}};
    }
    return nullptr;
}

// Whether a field can be edited, and the reason when it cannot. The rules are the planners' own
// rules, asked once with a harmless probe value so the answer cannot drift from the planner.
nlohmann::json Editable(const std::string& what, const PortRenamePlan& probe) {
    if (probe.ok) return {{"field", what}, {"allowed", true}};
    return {{"field", what}, {"allowed", false}, {"reason", probe.error}};
}

}  // namespace

nlohmann::json PortPanelChoice(const nlohmann::json& model, const nlohmann::json& state) {
    const nlohmann::json facts = model.value("facts", nlohmann::json::object());
    const std::string module = model.value("source_module", std::string{});
    const std::string old_name = facts.value("name", std::string{});
    if (module.empty() || old_name.empty()) return nlohmann::json::object();

    const std::string reconnect = state.value("reconnect", std::string{});
    if (!reconnect.empty()) {
        nlohmann::json reconnect_intent = {{"kind", "port_reconnect"},
                                           {"module", module}, {"port", old_name},
                                           {"signal", reconnect}};
        const std::string instance = state.value("instance", std::string{});
        if (!instance.empty()) reconnect_intent["instance"] = instance;
        return reconnect_intent;
    }

    const std::string name = state.value("name", old_name);
    if (name != old_name)
        return {{"kind", "port_rename"},
                {"module", module}, {"port", old_name}, {"new_name", name}};

    const std::string direction = state.value("direction", facts.value("direction", std::string{}));
    if (direction != facts.value("direction", std::string{}))
        return {{"kind", "port_direction"},
                {"module", module}, {"port", old_name}, {"direction", direction}};

    const int width = state.value("width", facts.value("width", 0));
    if (width != facts.value("width", 0))
        return {{"kind", "port_width"},
                {"module", module}, {"port", old_name}, {"width", width}};

    const std::string datatype = state.value("datatype", model.value("declared_net_type", std::string{}));
    if (datatype != model.value("declared_net_type", std::string{}) && !datatype.empty())
        return {{"kind", "port_datatype"},
                {"module", module}, {"port", old_name}, {"datatype", datatype}};

    const bool signed_flag = state.value("signed", model.value("declared_signed", false));
    if (signed_flag != model.value("declared_signed", false))
        return {{"kind", "port_signed"},
                {"module", module}, {"port", old_name}, {"signed", signed_flag}};

    return nlohmann::json::object();
}

nlohmann::json PortPanelModel(const nlohmann::json& graph, const nlohmann::json& files,
                              const std::string& port_id, const std::string& module) {
    nlohmann::json model = {{"schema", "sigflow.port-panel/1"},
                            {"ok", false},
                            {"problems", nlohmann::json::array()}};

    // `port_id` may be an id or a name; InspectPort wants the owning module's graph name and the
    // port's name, so the id is resolved here rather than pushed onto the caller.
    std::string port_name = port_id;
    std::string module_name = module;
    for (const auto& definition : Table(graph, "defs")) {
        if (!definition.is_object()) continue;
        for (const auto& id : definition.value("ports", nlohmann::json::array())) {
            if (!id.is_string()) continue;
            if (id.get<std::string>() != port_id) continue;
            module_name = definition.value("name", std::string{});
            for (const auto& entry : Table(graph, "ports"))
                if (entry.is_object() && entry.value("id", std::string{}) == port_id)
                    port_name = entry.value("name", std::string{});
        }
    }
    const PortFacts facts = InspectPort(graph, files, module_name, port_name);
    if (!facts.ok && facts.name.empty()) {
        model["problems"].push_back(
            {{"code", "PORT_NOT_FOUND"},
             {"severity", "error"},
             {"message", "the graph has no port '" + port_id + "'" + (module.empty() ? "" : " in '" + module + "'")}});
        return model;
    }
    model["facts"] = PortFactsToJson(facts);

    const nlohmann::json owner = OwnerOf(graph, facts.port_id);
    const std::string source_module =
        owner.is_object() ? SourceModuleName(owner.value("name", std::string{})) : module;
    model["source_module"] = source_module;

    // ---- bindings: what the port is connected to ----------------------------
    nlohmann::json bindings = nlohmann::json::array();
    for (const auto& binding : facts.bindings) {
        bindings.push_back({{"kind", binding.kind},
                            {"owner", binding.owner_name},
                            {"owner_id", binding.owner_id},
                            {"pin", binding.pin},
                            {"direction", binding.direction},
                            {"expression", binding.expression},
                            {"declared_width", binding.declared_width},
                            {"actual_width", binding.actual_width},
                            {"width_matches", binding.width_matches},
                            {"nets", binding.net_names},
                            {"drivers", binding.drivers}});
    }
    model["bindings"] = bindings;

    // ---- trace: every object that touches each net the port reaches -------------
    // "Trace the connection object" means: from this pin, which pins and ports share the wire?
    // The graph answers it directly -- walk the connections whose net_ids contain the net -- so the
    // panel can show the endpoints instead of only the port's own expression.
    {
        nlohmann::json trace = nlohmann::json::array();
        std::vector<std::pair<std::string, std::string>> net_names;   // id, name
        for (const auto& connection : Table(graph, "connections")) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", std::string{}) != facts.port_id) continue;
            for (const auto& net_id : connection.value("net_ids", nlohmann::json::array())) {
                if (!net_id.is_string()) continue;
                const std::string id = net_id.get<std::string>();
                bool known = false;
                for (const auto& seen : net_names) known = known || seen.first == id;
                if (known) continue;
                std::string name;
                int width = 0;
                for (const auto& net : Table(graph, "nets")) {
                    if (!net.is_object() || net.value("id", std::string{}) != id) continue;
                    name = net.value("name", std::string{});
                    width = net.value("width", 0);
                }
                net_names.emplace_back(id, name);
                nlohmann::json endpoints = nlohmann::json::array();
                for (const auto& other : Table(graph, "connections")) {
                    if (!other.is_object()) continue;
                    bool touches = false;
                    for (const auto& other_net : other.value("net_ids", nlohmann::json::array()))
                        if (other_net.is_string() && other_net.get<std::string>() == id) touches = true;
                    if (!touches) continue;
                    const std::string owner = other.value("owner", std::string{});
                    std::string owner_name;
                    std::string kind = "cell";
                    for (const auto& entry : Table(graph, "instances"))
                        if (entry.is_object() && entry.value("id", std::string{}) == owner) {
                            owner_name = entry.value("name", std::string{});
                            kind = "instance";
                        }
                    if (owner_name.empty())
                        for (const auto& entry : Table(graph, "ports"))
                            if (entry.is_object() && entry.value("id", std::string{}) == owner) {
                                owner_name = entry.value("name", std::string{});
                                kind = "port";
                            }
                    endpoints.push_back({{"kind", kind},
                                         {"owner", owner_name},
                                         {"is_this_port", owner == facts.port_id},
                                         {"pin", other.value("pin", std::string{})},
                                         {"direction", other.value("direction", std::string{})},
                                         {"expression", other.value("expr", std::string{})}});
                }
                trace.push_back({{"net", name}, {"width", width}, {"endpoints", endpoints}});
            }
        }
        model["trace"] = trace;
    }

    // Signedness is readable from the DECLARATION even though the IR does not carry it: the panel
    // says "as the source writes it", which is a fact, instead of "no" (a guess). It is read here,
    // once, and used both for display and for the signedness edit.
    bool declared_signed = false;
    std::string declared_signed_word;
    if (!source_module.empty() && owner.is_object()) {
        const std::string path = owner.value("file", std::string{});
        if (files.contains(path) && files.at(path).is_string()) {
            const PortDeclaration declaration = LocatePortDeclaration(
                files.at(path).get<std::string>(), source_module, facts.name);
            if (declaration.ok) {
                declared_signed = declaration.is_signed;
                declared_signed_word = declaration.signed_word;
            }
        }
    }
    model["declared_signed"] = declared_signed;
    // The declared range as the source spells it. The requirement asks the panel to show the width
    // RANGE, not only the number of bits, and a parameterised range is the interesting case: the
    // bits come from `W`, so the text says more than any resolved integer can.
    {
        std::string range_text;
        bool parameterised = false;
        if (!source_module.empty() && owner.is_object()) {
            const std::string path = owner.value("file", std::string{});
            if (files.contains(path) && files.at(path).is_string()) {
                const PortDeclaration declaration = LocatePortDeclaration(
                    files.at(path).get<std::string>(), source_module, facts.name);
                if (declaration.ok) {
                    range_text = declaration.range_text;
                    parameterised = declaration.range_is_parameterised;
                }
            }
        }
        // The text comes from the declaration, so the numbers must come from it too: taking
        // `ascending` from the graph while showing text from the file lets the two disagree, and the
        // panel would then label `[0:7]` as descending. A range whose bounds are not both integers
        // (a parameter, an expression) keeps the graph's answer and is flagged as parameterised.
        bool ascending = facts.ascending;
        int msb = facts.msb;
        int lsb = facts.lsb;
        {
            const auto number = [&range_text](std::size_t from, std::size_t to, int* value) {
                if (from >= to || to > range_text.size()) return false;
                bool digits = false;
                for (std::size_t at = from; at < to; ++at) {
                    const char c = range_text[at];
                    if (c < '0' || c > '9') return false;
                    digits = true;
                }
                if (!digits) return false;
                *value = std::atoi(range_text.substr(from, to - from).c_str());
                return true;
            };
            const std::size_t open = range_text.find('[');
            const std::size_t colon = range_text.find(':');
            const std::size_t close = range_text.find(']');
            int left = 0;
            int right = 0;
            if (open != std::string::npos && colon != std::string::npos && close != std::string::npos &&
                colon > open && close > colon && number(open + 1, colon, &left) &&
                number(colon + 1, close, &right)) {
                ascending = left < right;
                msb = std::max(left, right);
                lsb = std::min(left, right);
            }
        }
        model["declared_range"] = {{"text", range_text},
                                   {"parameterised", parameterised},
                                   {"ascending", ascending},
                                   {"msb", msb},
                                   {"lsb", lsb}};
    }
    // The net type is likewise a source fact, not an IR field.
    std::string declared_net_type;
    if (!source_module.empty() && owner.is_object()) {
        const std::string path = owner.value("file", std::string{});
        if (files.contains(path) && files.at(path).is_string()) {
            const PortDeclaration declaration = LocatePortDeclaration(
                files.at(path).get<std::string>(), source_module, facts.name);
            if (declaration.ok) declared_net_type = declaration.net_type;
        }
    }
    model["declared_net_type"] = declared_net_type;
    model["declared_signed_word"] = declared_signed_word;

    // ---- validation: the four cases the brief names -------------------------
    nlohmann::json& problems = model["problems"];
    for (const auto& binding : facts.bindings) {
        if (!binding.width_matches)
            problems.push_back({{"code", "WIDTH_MISMATCH"},
                                {"severity", "warning"},
                                {"object", binding.owner_name + "." + binding.pin},
                                {"message", "the connection carries " + std::to_string(binding.actual_width) +
                                                " bit(s) but the port declares " +
                                                std::to_string(binding.declared_width)}});
        if (binding.actual_width == 0)
            problems.push_back({{"code", "UNDEFINED_SIGNAL"},
                                {"severity", "error"},
                                {"object", binding.owner_name + "." + binding.pin},
                                {"message", "the connection reaches no signal"}});
        const bool opposite = (facts.direction == "input" && binding.direction == "output") ||
                              (facts.direction == "output" && binding.direction == "input");
        if (opposite)
            problems.push_back({{"code", "DIRECTION_CONFLICT"},
                                {"severity", "error"},
                                {"object", binding.owner_name + "." + binding.pin},
                                {"message", "the binding drives the port the other way"}});
    }
    if (!facts.declaration_located)
        problems.push_back(nlohmann::json{{"code", "NOT_IN_SOURCE"},
                                          {"severity", "error"},
                                          {"message", facts.declaration_ambiguous
                                                          ? "the declaration is ambiguous in the source"
                                                          : "no declaration was found in the source"}});

    // ---- editability: ask the planners ------------------------------------
    nlohmann::json editability = nlohmann::json::array();
    if (!source_module.empty() && owner.is_object()) {
        const std::string path = owner.value("file", std::string{});
        const std::string name = facts.name;
        const std::string probe_name = name + "_renamed";
        editability.push_back(Editable("name", PlanPortRename(graph, files, source_module, name, probe_name)));
        const std::string other_direction = facts.direction == "input" ? "output" : "input";
        editability.push_back(
            Editable("direction", PlanPortDirection(graph, files, source_module, name, other_direction)));
        editability.push_back(
            Editable("width", PlanPortWidth(graph, files, source_module, name, facts.width == 8 ? 16 : 8)));
        editability.push_back(Editable("signed", PlanPortSigned(graph, files, source_module, name,
                                                               !declared_signed)));
        // The net type that the body allows: `reg` when the driver is procedural or absent,
        // `wire` otherwise. Asking the planner with a probe value is what keeps the two in step.
        editability.push_back(Editable("datatype", PlanPortDataType(
                                                      graph, files, source_module, name,
                                                      declared_net_type == "reg" ? "wire" : "reg")));
        (void)path;
    } else {
        for (const char* field : {"name", "direction", "width", "signed", "datatype"})
            editability.push_back({{"field", field},
                                   {"allowed", false},
                                   {"reason", "the port has no declaration in the loaded sources"}});
    }
    model["editability"] = editability;

    // ---- reconnect candidates ---------------------------------------------
    // Every signal of every module that holds an instance of this port is a candidate, and each
    // one is judged by asking the reconnect planner itself. That is the only way the list cannot
    // drift from what Apply will accept: an entry marked allowed is one the planner would accept
    // right now, and a refused entry carries the planner's own sentence.
    nlohmann::json candidates = nlohmann::json::array();
    if (!source_module.empty()) {
        std::set<std::string> seen;
        std::vector<std::string> names;
        for (const auto& definition : Table(graph, "defs")) {
            if (!definition.is_object()) continue;
            bool holds_instance = false;
            for (const auto& instance : Table(graph, "instances")) {
                if (!instance.is_object()) continue;
                if (instance.value("parent", std::string{}) != definition.value("id", std::string{})) continue;
                if (SourceModuleName(instance.value("module_ref", std::string{})) != source_module) continue;
                holds_instance = true;
            }
            if (!holds_instance) continue;
            for (const auto& net : Table(graph, "nets")) {
                if (!net.is_object()) continue;
                if (net.value("parent", std::string{}) != definition.value("id", std::string{})) continue;
                const std::string name = net.value("name", std::string{});
                if (name.empty() || !seen.insert(name).second) continue;
                names.push_back(name);
            }
            for (const auto& id : definition.value("ports", nlohmann::json::array())) {
                if (!id.is_string()) continue;
                for (const auto& entry : Table(graph, "ports")) {
                    if (!entry.is_object() || entry.value("id", std::string{}) != id.get<std::string>()) continue;
                    const std::string name = entry.value("name", std::string{});
                    if (name.empty() || name == facts.name || !seen.insert(name).second) continue;
                    names.push_back(name);
                }
            }
        }
        std::sort(names.begin(), names.end());
        // A port bound by several instances needs a choice; when there is exactly one, name it so
        // the candidate list is about that binding and not about an ambiguity.
        nlohmann::json instances = nlohmann::json::array();
        for (const auto& instance : facts.instance_names) instances.push_back(instance);
        model["reconnect_instances"] = instances;
        const std::string only_instance =
            facts.instance_names.size() == 1 ? facts.instance_names.front() : std::string{};
        model["reconnect_instance"] = only_instance;
        for (const auto& name : names) {
            const PortRenamePlan probe =
                PlanPortReconnect(graph, files, source_module, facts.name, name, only_instance);
            candidates.push_back({{"signal", name},
                                  {"allowed", probe.ok},
                                  {"reason", probe.ok ? std::string{} : probe.error}});
            if (candidates.size() >= 64) break;
        }
    }
    model["reconnect_candidates"] = candidates;
    model["ok"] = true;
    return model;
}

}  // namespace sigflow::graph_edit::u2
