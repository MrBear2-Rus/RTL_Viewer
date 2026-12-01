#include "graph_edit/u7_structure.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message,
             const Json& extra = Json::object()) {
    Json result = {{"schema", kStructureSchema}, {"ok", false},
                   {"refusal", {{"code", code}, {"message", message}}}};
    if (extra.is_object()) {
        for (const auto& item : extra.items()) result[item.key()] = item.value();
    }
    return result;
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

// Every instance of `definition`, as (instance name, parent definition name).
Json Users(const Json& graph, const std::string& definition_name) {
    Json users = Json::array();
    for (const auto& instance : graph.value("instances", Json::array())) {
        if (!instance.is_object()) continue;
        if (instance.value("module_ref", "") != definition_name) continue;
        users.push_back({{"id", instance.value("id", "")},
                         {"name", instance.value("name", "")},
                         {"parent", instance.value("parent", "")}});
    }
    return users;
}

// The bindings of one port across every instance of the definition.
Json BindingsOfPort(const Json& graph, const std::string& definition_name,
                    const std::string& port) {
    Json bindings = Json::array();
    for (const auto& instance : graph.value("instances", Json::array())) {
        if (!instance.is_object()) continue;
        if (instance.value("module_ref", "") != definition_name) continue;
        for (const auto& connection : graph.value("connections", Json::array())) {
            if (!connection.is_object()) continue;
            if (connection.value("owner", "") != instance.value("id", "")) continue;
            if (connection.value("pin", "") != port) continue;
            bindings.push_back({{"instance", instance.value("name", "")},
                                {"instance_id", instance.value("id", "")},
                                {"pin", port},
                                {"connection", connection.value("id", "")},
                                {"connected", !connection.value("net_ids", Json::array()).empty()}});
        }
    }
    return bindings;
}

Json EmptyPlan() {
    return {{"schema", kStructureSchema},
            {"files_added", Json::array()},
            {"files_removed", Json::array()},
            {"definitions_added", Json::array()},
            {"definitions_removed", Json::array()},
            {"definitions_cloned", Json::array()},
            {"instances_affected", Json::array()},
            {"ports_repaired", Json::array()},
            {"parameters_reexpanded", Json::array()},
            {"config_uncovered", Json::array()},
            {"confirmation_required", false}};
}

Json Finish(Json plan, const std::string& note) {
    const bool broad = plan["instances_affected"].size() > 1 ||
                       !plan["definitions_removed"].empty() ||
                       !plan["files_removed"].empty();
    plan["confirmation_required"] = broad;
    plan["counts"] = {{"files_added", plan["files_added"].size()},
                      {"files_removed", plan["files_removed"].size()},
                      {"definitions_added", plan["definitions_added"].size()},
                      {"definitions_removed", plan["definitions_removed"].size()},
                      {"definitions_cloned", plan["definitions_cloned"].size()},
                      {"instances_affected", plan["instances_affected"].size()},
                      {"config_uncovered", plan["config_uncovered"].size()}};
    plan["note"] = note;
    plan["ok"] = true;
    return plan;
}

}  // namespace

Json PlanStructureChange(const Json& graph, const Json& config, const Json& request) {
    if (!request.is_object()) {
        return Refusal("structure.bad_request", "the request must be an object");
    }
    const std::string kind = request.value("kind", "");
    const std::string name = request.value("name", "");
    if (kind.empty()) {
        return Refusal("structure.missing_field", "the request needs a kind");
    }

    if (kind == "add_definition") {
        if (name.empty()) {
            return Refusal("structure.missing_field", "add_definition needs a name");
        }
        if (FindDef(graph, name) != nullptr) {
            return Refusal("structure.definition_exists",
                           "a definition named " + name + " already exists");
        }
        Json plan = EmptyPlan();
        const std::string file = request.value("file", name + ".v");
        plan["files_added"].push_back(file);
        plan["definitions_added"].push_back(
            {{"name", name}, {"file", file},
             {"ports", request.value("ports", Json::array())},
             {"group", "definition+file"}});
        // An added definition is not used by anyone yet, so nothing else moves.
        return Finish(plan, "a new definition brings its own file; no instance is affected "
                            "until one is placed");
    }

    if (kind == "delete_definition") {
        const Json* def = FindDef(graph, name);
        if (def == nullptr) {
            return Refusal("structure.unknown_definition", "no definition named " + name);
        }
        const Json users = Users(graph, def->value("name", ""));
        if (!users.empty()) {
            Json names = Json::array();
            for (const auto& user : users) names.push_back(user.value("name", ""));
            return Refusal("structure.definition_in_use",
                           def->value("name", "") + " is instantiated by " +
                               std::to_string(users.size()) + " instance(s); remove or "
                               "re-point them first",
                           {{"users", names}});
        }
        Json plan = EmptyPlan();
        plan["definitions_removed"].push_back(def->value("name", ""));
        const std::string file = def->value("file", "");
        if (!file.empty()) plan["files_removed"].push_back(file);
        return Finish(plan, "the definition is unused, so removing it touches only its own "
                            "file");
    }

    if (kind == "clone_for_instance") {
        const std::string instance_name = request.value("instance", "");
        if (instance_name.empty()) {
            return Refusal("structure.missing_field",
                           "clone_for_instance needs an instance");
        }
        Json target;
        bool found = false;
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("name", "") != instance_name &&
                instance.value("id", "") != instance_name) {
                continue;
            }
            target = instance;
            found = true;
        }
        if (!found) {
            return Refusal("structure.unknown_instance",
                           "no instance named " + instance_name);
        }
        const std::string module = target.value("module_ref", "");
        const Json* def = FindDef(graph, module);
        if (def == nullptr) {
            return Refusal("structure.unknown_definition",
                           "the instance refers to a missing definition " + module);
        }
        const std::string clone_name = module + "_" + target.value("name", "");
        Json plan = EmptyPlan();
        plan["definitions_cloned"].push_back(
            {{"from", module}, {"to", clone_name},
             {"instance", target.value("name", "")},
             {"note", "the clone carries the definition's body so this one instance can "
                      "diverge without changing its siblings"}});
        plan["instances_affected"].push_back(target.value("name", ""));
        const Json users = Users(graph, module);
        if (users.size() > 1) {
            Json others = Json::array();
            for (const auto& user : users) {
                if (user.value("name", "") == target.value("name", "")) continue;
                others.push_back(user.value("name", ""));
            }
            plan["siblings_unchanged"] = others;
        }
        return Finish(plan, "the clone isolates the change to one instance; every sibling "
                            "keeps the shared definition");
    }

    if (kind == "remove_port") {
        const std::string port = request.value("port", "");
        if (name.empty() || port.empty()) {
            return Refusal("structure.missing_field", "remove_port needs a definition and a "
                                                      "port");
        }
        const Json* def = FindDef(graph, name);
        if (def == nullptr) {
            return Refusal("structure.unknown_definition", "no definition named " + name);
        }
        const Json bindings = BindingsOfPort(graph, def->value("name", ""), port);
        const std::string repair = request.value("repair", "");
        if (!bindings.empty() && repair.empty()) {
            return Refusal("structure.port_in_use",
                           "port " + port + " is bound on " +
                               std::to_string(bindings.size()) + " instance(s); declare a "
                               "repair so the bindings are not silently dropped",
                           {{"bindings", bindings}});
        }
        if (repair != "" && repair != "disconnect" && repair != "remap") {
            return Refusal("structure.unknown_repair",
                           "repair must be 'disconnect' or 'remap'");
        }
        Json plan = EmptyPlan();
        for (const auto& binding : bindings) {
            plan["ports_repaired"].push_back(
                {{"instance", binding.value("instance", "")},
                 {"pin", port},
                 {"repair", repair},
                 {"connected", binding.value("connected", false)}});
            plan["instances_affected"].push_back(binding.value("instance", ""));
        }
        if (bindings.empty()) {
            plan["ports_repaired"].push_back(
                {{"instance", ""}, {"pin", port},
                 {"repair", "none needed"}, {"connected", false}});
        }
        return Finish(plan, bindings.empty()
                                ? "no instance binds this port, so removing it is local"
                                : "the declared repair covers every binding of the port");
    }

    if (kind == "set_parameter") {
        const std::string instance_name = request.value("instance", "");
        const std::string parameter = request.value("parameter", "");
        if (instance_name.empty() || parameter.empty()) {
            return Refusal("structure.missing_field",
                           "set_parameter needs an instance and a parameter");
        }
        Json target;
        bool found = false;
        for (const auto& instance : graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("name", "") != instance_name &&
                instance.value("id", "") != instance_name) {
                continue;
            }
            target = instance;
            found = true;
        }
        if (!found) {
            return Refusal("structure.unknown_instance",
                           "no instance named " + instance_name);
        }
        const std::string module = target.value("module_ref", "");
        const Json users = Users(graph, module);
        Json plan = EmptyPlan();
        // A parameter change on a shared module must not silently re-expand the siblings.
        if (users.size() > 1) {
            const std::string clone_name = module + "_" + target.value("name", "");
            plan["definitions_cloned"].push_back(
                {{"from", module}, {"to", clone_name},
                 {"instance", target.value("name", "")},
                 {"note", "a parameter change on a shared module would otherwise re-expand "
                          "every instance of it"}});
        }
        plan["parameters_reexpanded"].push_back(
            {{"instance", target.value("name", "")},
             {"module", module},
             {"parameter", parameter},
             {"value", request.contains("value") ? request["value"] : Json()}});
        plan["instances_affected"].push_back(target.value("name", ""));
        // The configuration may not cover this parameter at all: say so.
        const Json params = config.value("params", Json::object());
        if (!params.contains(parameter)) {
            plan["config_uncovered"].push_back(
                {{"parameter", parameter},
                 {"why", "the project configuration does not set this parameter, so the "
                         "value is only visible on this instance"}});
        } else if (Text(params[parameter]) !=
                   Text(request.contains("value") ? request["value"] : Json())) {
            plan["config_uncovered"].push_back(
                {{"parameter", parameter},
                 {"why", "the configuration sets this parameter to " +
                             Text(params[parameter]) + ", which now disagrees with the "
                             "instance"}});
        }
        return Finish(plan, plan["definitions_cloned"].empty()
                                ? "the parameter change touches one instance"
                                : "the change was isolated by cloning the module first");
    }

    return Refusal("structure.unknown_kind", "unknown request kind '" + kind + "'");
}

}  // namespace sigflow::graph_edit
