#include "graph_edit/u2_template.h"

#include <algorithm>
#include <cctype>
#include <set>
#include <string>
#include <vector>

#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

bool IsIdentifier(const std::string& text) {
    if (text.empty()) return false;
    const auto start = static_cast<unsigned char>(text.front());
    if (!(std::isalpha(start) || text.front() == '_')) return false;
    for (const char character : text) {
        const auto code = static_cast<unsigned char>(character);
        if (!(std::isalnum(code) || character == '_' || character == '$')) return false;
    }
    return true;
}

Json Problem(const std::string& code, const std::string& message,
             const std::string& path = "") {
    Json problem = {{"code", code}, {"message", message}};
    if (!path.empty()) problem["path"] = path;
    return problem;
}

void Require(Json* problems, bool condition, const std::string& code,
             const std::string& message, const std::string& path = "") {
    if (!condition) problems->push_back(Problem(code, message, path));
}

const char* kNotEstablished[] = {"semantics", "emission", "proof", "state_boundary",
                                 "parameterization", "reference_ports", "behaviour"};

const char* kLimits[] = {
    "the entry stores a boundary template, not RTL: no 'content' text, no "
    "emit_function and no proof_checker",
    "saving a preview never establishes semantics, RTL emission or proof",
    "clock/reset/enable roles are not inferred from names; every port keeps role "
    "'unclassified'",
    "no parameters are derived; the template is not parameterizable in this layer",
    "entries are immutable at (name, version): a changed preview needs a new "
    "version, and no upgrade/migration of stored entries is implemented",
};

}  // namespace

Json ValidateFragment(const Json& fragment) {
    Json problems = Json::array();
    if (!fragment.is_object()) {
        problems.push_back(Problem("library.invalid_fragment",
                                   "a fragment preview must be an object"));
        return {{"ok", false}, {"problems", problems}};
    }
    for (const char* key : {"schema", "name", "status", "refusal", "source",
                            "definition", "selection", "ports", "nets",
                            "internal_nets", "constants", "objects", "loop_check",
                            "diagnostics", "capabilities", "limits",
                            "preview_only"}) {
        Require(&problems, fragment.contains(key), "library.fragment_missing_key",
                std::string("the fragment has no '") + key + "' entry", key);
    }
    if (fragment.contains("ports")) {
        const Json& ports = fragment["ports"];
        if (!ports.is_array()) {
            problems.push_back(Problem("library.fragment_bad_ports",
                                       "'ports' must be an array", "ports"));
        } else {
            for (std::size_t index = 0; index < ports.size(); ++index) {
                const Json& port = ports[index];
                const std::string path = "ports[" + std::to_string(index) + "]";
                if (!port.is_object()) {
                    problems.push_back(Problem("library.fragment_bad_port",
                                               "a port must be an object", path));
                    continue;
                }
                for (const char* key : {"schema", "name", "direction", "width",
                                        "bits"}) {
                    Require(&problems, port.contains(key),
                            "library.port_missing_key",
                            std::string("the port has no '") + key + "' entry",
                            path + "." + key);
                }
            }
        }
    }
    if (fragment.contains("nets")) {
        const Json& nets = fragment["nets"];
        if (!nets.is_array()) {
            problems.push_back(Problem("library.fragment_bad_nets",
                                       "'nets' must be an array", "nets"));
        } else {
            for (std::size_t index = 0; index < nets.size(); ++index) {
                const Json& net = nets[index];
                const std::string path = "nets[" + std::to_string(index) + "]";
                if (!net.is_object()) {
                    problems.push_back(Problem("library.fragment_bad_net",
                                               "a net must be an object", path));
                    continue;
                }
                for (const char* key : {"name", "width", "bits"}) {
                    Require(&problems, net.contains(key), "library.net_missing_key",
                            std::string("the net has no '") + key + "' entry",
                            path + "." + key);
                }
            }
        }
    }
    // A refused preview must carry its refusal; an accepted one must not pretend.
    if (fragment.contains("status") && fragment.value("status", "") == "refused") {
        Require(&problems, fragment.contains("refusal") &&
                               !fragment["refusal"].is_null(),
                "library.fragment_refusal_missing",
                "a refused preview carries no refusal block", "refusal");
    }
    return {{"ok", problems.empty()}, {"problems", problems}};
}

std::string TemplateId(const std::string& name, int version) {
    const Json payload = {{"name", name}, {"version", version}};
    const std::string digest = sigflow::sync::Sha256Hex(payload.dump());
    return "tmpl-" + digest.substr(0, 16);
}

std::string EntryDigest(const Json& entry) {
    Json body = entry;
    body.erase("digest");
    return "sha256:" + sigflow::sync::Sha256Hex(body.dump());
}

Json BuildEntry(const Json& fragment, const std::string& name, int version) {
    const Json validation = ValidateFragment(fragment);
    if (!validation.value("ok", false)) {
        return {{"ok", false},
                {"refusal", {{"code", "library.invalid_fragment"},
                             {"message", "the fragment preview does not validate"},
                             {"problems", validation["problems"]}}}};
    }
    if (!IsIdentifier(name)) {
        return {{"ok", false},
                {"refusal", {{"code", "library.invalid_name"},
                             {"message", "the entry name must be a Verilog "
                                         "identifier, got '" + name + "'"}}}};
    }
    if (version < 1) {
        return {{"ok", false},
                {"refusal", {{"code", "library.invalid_version"},
                             {"message", "the entry version must be an integer >= 1"}}}};
    }
    const Json source = fragment.value("source", Json::object());
    const Json captured = source.value("captured_config", Json::object());
    Json provenance = {
        {"kind", "extracted"},
        {"snapshot_id", source.value("snapshot_id", "")},
        {"graph_version", source.value("graph_version", "")},
        {"source_mode", source.value("mode", "")},
        {"definition_id", source.value("definition_id", "")},
        {"definition_name", source.value("definition_name", "")},
        {"definition_source_grade", source.value("definition_source_grade", "unknown")},
        {"fragment_schema", fragment.value("schema", "")},
        {"fragment_digest", "sha256:" + sigflow::sync::Sha256Hex(fragment.dump())},
        {"synth_id", captured.is_object() ? captured.value("synth_id", "")
                                          : std::string()},
        {"netlist_digest", captured.is_object()
                               ? captured.value("netlist_digest", "")
                               : std::string()},
    };
    // The mirrored source keeps the same field names so the frozen-config /
    // reference-definition distinction is queryable without opening the preview.
    Json mirror = Json::object();
    for (const char* key : {"schema", "mode", "snapshot_id", "graph_version"}) {
        mirror[key] = source.value(key, "");
    }
    for (const char* key : {"definition_id", "definition_name",
                            "definition_source_grade"}) {
        if (source.contains(key)) mirror[key] = source[key];
    }
    Json ports = Json::array();
    Json pins = Json::array();
    for (const auto& port : fragment.value("ports", Json::array())) {
        if (!port.is_object()) continue;
        Json type = {{"class", "bit_vector"},
                     {"width", port.value("width", 1)},
                     {"signed", false},
                     {"four_state", true}};
        ports.push_back({{"name", port.value("name", "")},
                         {"direction", port.value("direction", "input")},
                         {"type", type},
                         {"role", "unclassified"}});
        const std::string side = port.value("direction", "input") == "input"
                                     ? "left" : "right";
        pins.push_back({{"port", port.value("name", "")},
                        {"side", side},
                        {"offset", 0.0}});
    }
    Json definition = {
        {"schema", "sigflow.ir/component-definition/1"},
        {"name", name},
        {"version", std::to_string(version)},
        {"ports", ports},
        {"symbol", {{"shape", "rectangle"}, {"pins", pins}}},
        {"emit_function", nullptr},
        {"proof_checker", nullptr},
        {"capabilities", {{"library_persistence", true},
                          {"semantics", false},
                          {"emission", false},
                          {"proof", false}}},
    };
    Json not_established = Json::array();
    for (const char* capability : kNotEstablished) not_established.push_back(capability);
    Json limits = Json::array();
    for (const char* limit : kLimits) limits.push_back(limit);
    Json entry = {
        {"schema", kTemplateSchema},
        {"id", TemplateId(name, version)},
        {"name", name},
        {"version", version},
        {"kind", "extracted-fragment"},
        {"status", fragment.value("status", "")},
        {"source", mirror},
        {"definition", definition},
        {"fragment", fragment},
        {"provenance", provenance},
        {"capabilities", {{"library_persistence", true},
                          {"semantics", false},
                          {"emission", false},
                          {"proof", false},
                          {"state_boundary", false},
                          {"parameterization", false},
                          {"reference_ports", false},
                          {"behaviour", false}}},
        {"established", Json::array({"library_persistence"})},
        {"not_established", not_established},
        {"limits", limits},
    };
    entry["digest"] = EntryDigest(entry);
    return {{"ok", true}, {"entry", entry}};
}

Json VerifyLibrary(const Json& library) {
    Json report = {{"schema", nullptr},
                   {"ok", false},
                   {"counts", {{"entries", 0}, {"valid", 0}, {"invalid", 0},
                               {"problems", 0}}},
                   {"entries", Json::array()},
                   {"duplicates", Json::array()},
                   {"problems", Json::array()}};
    if (!library.is_object()) {
        report["problems"].push_back(Problem("library.invalid_schema",
                                            "the library is not an object"));
        report["counts"]["problems"] = 1;
        return report;
    }
    report["schema"] = library.value("schema", "");
    if (!library.contains(kTemplateEntriesKey) ||
        !library[kTemplateEntriesKey].is_array()) {
        report["problems"].push_back(Problem(
            "library.invalid_schema",
            std::string("the library has no '") + kTemplateEntriesKey + "' array"));
        report["counts"]["problems"] = report["problems"].size();
        return report;
    }
    std::set<std::pair<std::string, int>> seen;
    int valid = 0;
    int invalid = 0;
    int index = 0;
    for (const auto& entry : library[kTemplateEntriesKey]) {
        Json row = {{"index", index}, {"name", ""}, {"version", 0},
                    {"status", "invalid"}, {"digest", ""}, {"problems", Json::array()}};
        ++index;
        if (!entry.is_object()) {
            row["problems"].push_back(Problem("library.entry_invalid",
                                              "an entry must be an object"));
            ++invalid;
            report["entries"].push_back(row);
            continue;
        }
        const std::string name = entry.value("name", "");
        const int version = entry.value("version", 0);
        row["name"] = name;
        row["version"] = version;
        row["digest"] = entry.value("digest", "");
        if (!IsIdentifier(name)) {
            row["problems"].push_back(Problem(
                "library.invalid_entry_name",
                "the entry name '" + name + "' is not a Verilog identifier"));
        }
        if (version < 1) {
            row["problems"].push_back(Problem(
                "library.invalid_version",
                "the entry version must be an integer >= 1"));
        }
        if (entry.value("schema", "") != kTemplateSchema) {
            row["problems"].push_back(Problem(
                "library.entry_schema_mismatch",
                "the entry schema is not " + std::string(kTemplateSchema)));
        }
        const std::string stored = entry.value("digest", "");
        const std::string computed = EntryDigest(entry);
        if (stored != computed) {
            row["problems"].push_back(Problem(
                "library.digest_mismatch",
                "the stored digest does not match the entry content"));
        }
        if (!seen.insert({name, version}).second) {
            row["problems"].push_back(Problem(
                "library.duplicate_entry",
                "another entry already uses this name and version"));
            report["duplicates"].push_back(Json::array({name, version}));
        }
        if (row["problems"].empty()) {
            row["status"] = "valid";
            ++valid;
        } else {
            ++invalid;
            for (const auto& problem : row["problems"]) {
                report["problems"].push_back(problem);
            }
        }
        report["entries"].push_back(row);
    }
    report["counts"]["entries"] = index;
    report["counts"]["valid"] = valid;
    report["counts"]["invalid"] = invalid;
    report["counts"]["problems"] = report["problems"].size() + invalid;
    report["ok"] = invalid == 0 && report["problems"].empty();
    return report;
}

}  // namespace sigflow::graph_edit
