#include "graph_edit/u2_delta.h"

#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_source.h"

namespace sigflow::graph_edit {
namespace {

const char* kTelemetry[] = {"pass_observations", "transformation_events"};

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

bool IsIdentChar(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '$';
}

std::string Strip(const std::string& text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return text.substr(begin, end - begin);
}

Json Check(const std::string& id, bool ok, const std::string& detail) {
    return {{"id", id}, {"ok", ok}, {"detail", detail}};
}

}  // namespace

Json ModuleDeclarations(const std::string& text) {
    const std::string mask = MaskCommentsAndStrings(text);
    Json names = Json::array();
    std::size_t index = 0;
    while (index < mask.size()) {
        if (mask.compare(index, 6, "module") != 0) {
            ++index;
            continue;
        }
        const bool before = index == 0 ||
                            !(IsIdentChar(mask[index - 1]) || mask[index - 1] == '.');
        if (!before) {
            ++index;
            continue;
        }
        std::size_t cursor = index + 6;
        while (cursor < mask.size() &&
               std::isspace(static_cast<unsigned char>(mask[cursor]))) {
            ++cursor;
        }
        const std::size_t start = cursor;
        while (cursor < mask.size() && IsIdentChar(mask[cursor])) ++cursor;
        if (cursor > start) {
            const std::string name = mask.substr(start, cursor - start);
            // `endmodule` never reaches here (it starts with `e`), but a keyword can.
            if (name != "module" && name != "endmodule") names.push_back(name);
        }
        index = cursor > index ? cursor : index + 1;
    }
    return names;
}

Json DefinitionPayload(const Json& definition) {
    if (!definition.is_object()) return definition;
    Json payload = definition;
    for (const char* key : kTelemetry) payload.erase(key);
    return payload;
}

Json VerifyAdditiveProof(const Json& base_graph, const Json& candidate_graph,
                         const std::string& candidate_text,
                         const std::string& module, bool instantiated) {
    if (module.empty()) {
        return {{"ok", false},
                {"schema", kAdditiveProofSchema},
                {"refusal", {{"code", "delta.no_module"},
                             {"message", "the proof needs the module it is about"}}}};
    }
    Json checks = Json::array();

    // 1. Every pre-existing definition re-projects byte-identically.
    Json payloads = Json::object();
    for (const auto& def : base_graph.value("defs", Json::array())) {
        if (!def.is_object()) continue;
        const std::string name = def.value("name", "");
        payloads[name] = DefinitionPayload(def).dump();
    }
    std::vector<std::string> broken;
    for (const auto& item : payloads.items()) {
        bool found = false;
        for (const auto& def : candidate_graph.value("defs", Json::array())) {
            if (!def.is_object()) continue;
            if (def.value("name", "") != item.key()) continue;
            found = DefinitionPayload(def).dump() == item.value().get<std::string>();
            break;
        }
        if (!found) broken.push_back(item.key());
    }
    Json broken_list = Json::array();
    for (const auto& name : broken) broken_list.push_back(name);
    checks.push_back(Check("delta.preserved", broken.empty(),
                           broken.empty()
                               ? "every pre-existing definition re-projects identically"
                               : "these definitions changed: " + broken_list.dump()));

    // 2./3. The new module is declared, exactly once.
    const Json declarations = ModuleDeclarations(candidate_text);
    int occurrences = 0;
    for (const auto& name : declarations) {
        if (Text(name) == module) ++occurrences;
    }
    checks.push_back(Check("delta.present", occurrences >= 1,
                           occurrences >= 1
                               ? "the candidate text declares " + module
                               : "the candidate text does not declare " + module));
    checks.push_back(Check("delta.declared_once", occurrences <= 1,
                           occurrences <= 1
                               ? "the module is declared once"
                               : "the module is declared " +
                                     std::to_string(occurrences) + " times"));

    // 4. When instantiated, the candidate graph really contains the instance.
    if (instantiated) {
        bool present = false;
        for (const auto& instance : candidate_graph.value("instances", Json::array())) {
            if (!instance.is_object()) continue;
            if (instance.value("module_ref", "") == module) present = true;
        }
        checks.push_back(Check(
            "delta.instantiated", present,
            present ? "the candidate graph instantiates " + module
                    : "the candidate graph has no instance of " + module));
    }

    bool ok = true;
    std::string failed;
    for (const auto& check : checks) {
        if (!check.value("ok", false)) {
            ok = false;
            if (failed.empty()) failed = check.value("id", "");
        }
    }
    Json result = {{"schema", kAdditiveProofSchema},
                   {"module", module},
                   {"ok", ok},
                   {"checks", checks},
                   {"counts", {{"checks", checks.size()},
                               {"failed", ok ? 0 : 1}}}};
    if (!ok) {
        // Report the numbers, not just the verdict: a refusal has to say what the
        // proof actually found.
        Json details = {{"definitions", payloads.size()},
                        {"declarations", declarations.size()},
                        {"occurrences", occurrences},
                        {"instantiated", instantiated}};
        Json refusal = {{"code", "delta." + failed.substr(failed.find('.') + 1)},
                        {"message", "the additive delta could not be proved"},
                        {"failed_check", failed},
                        {"details", details}};
        if (!broken.empty()) refusal["details"]["changed_definitions"] = broken_list;
        result["refusal"] = refusal;
    } else {
        result["refusal"] = nullptr;
    }
    return result;
}

}  // namespace sigflow::graph_edit
