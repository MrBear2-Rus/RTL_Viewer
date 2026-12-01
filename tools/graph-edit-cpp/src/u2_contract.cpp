#include "graph_edit/u2_contract.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kContractSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

// A source location is a file plus a span; either alone is not a location.
bool HasSpan(const Json& record) {
    if (!record.is_object()) return false;
    const Json location = record.value("source", record.value("location", Json::object()));
    if (!location.is_object()) return false;
    if (!location.contains("file") || !location["file"].is_string()) return false;
    if (location.value("file", "").empty()) return false;
    const bool start = location.contains("start") && location["start"].is_number();
    const bool end = location.contains("end") && location["end"].is_number();
    return start && end;
}

std::string KindOf(const Json& record) {
    if (!record.is_object()) return "";
    return record.value("kind", record.value("provenance_kind", ""));
}

}  // namespace

Json CheckProvenance(const Json& record) {
    if (!record.is_object()) {
        return Refusal("contract.bad_provenance",
                       "a provenance record must be an object");
    }
    const std::string kind = KindOf(record);
    if (kind != "source" && kind != "extracted") {
        return Refusal("contract.bad_provenance",
                       "the provenance kind must be 'source' or 'extracted', got '" +
                           kind + "'");
    }
    const bool span = HasSpan(record);
    if (kind == "extracted" && span) {
        // The rule this module exists for.
        return Refusal("contract.masquerade",
                       "an extracted record carries a source location: extraction and "
                       "copying do not produce a source mapping, so claiming one "
                       "presents history as if it were the new object's source");
    }
    if (kind == "source" && !span) {
        return Refusal("contract.missing_source",
                       "a source record must carry its file and span; without them it "
                       "is not a mapping at all");
    }
    Json result = {{"schema", kContractSchema},
                   {"ok", true},
                   {"kind", kind},
                   {"has_span", span}};
    if (kind == "extracted") {
        result["note"] = "extracted: has no source mapping, and must not be given one";
        if (record.contains("from")) result["from"] = record["from"];
    }
    return result;
}

Json CloneInstance(const Json& instance, const std::string& new_id) {
    if (!instance.is_object()) {
        return Refusal("contract.bad_instance", "the instance must be an object");
    }
    if (new_id.empty()) {
        return Refusal("contract.bad_instance",
                       "a copy needs an explicit new id: minting one silently would "
                       "hide the identity change");
    }
    if (instance.value("id", "") == new_id) {
        return Refusal("contract.duplicate_identity",
                       "the copy's id equals the original's id, so the copy would not "
                       "be a new object");
    }
    Json copy = instance;
    const std::string original = instance.value("id", "");
    copy["id"] = new_id;
    copy["copied_from"] = original;
    // The copy is an extraction of the original, not a source object: it keeps no
    // source mapping, whatever the original had.
    copy["provenance"] = {{"kind", "extracted"},
                          {"from", original},
                          {"source", nullptr},
                          {"note", "copied from " + original +
                                       "; a copy has no source location of its own"}};
    copy.erase("source");
    copy.erase("location");
    Json check = CheckProvenance(copy["provenance"]);
    if (!check.value("ok", false)) return check;
    Json result = {{"schema", kContractSchema},
                   {"ok", true},
                   {"instance", copy},
                   {"new_id", new_id},
                   {"copied_from", original},
                   {"provenance", check}};
    return result;
}

Json CheckInstanceContract(const Json& instance) {
    if (!instance.is_object()) {
        return Refusal("contract.bad_instance", "the instance must be an object");
    }
    Json problems = Json::array();
    if (instance.value("id", "").empty()) {
        problems.push_back({{"code", "contract.missing_id"},
                            {"message", "an instance needs an id"}});
    }
    // The library is locked by id, version and digest together: a version alone can be
    // re-published, a digest alone cannot be named.
    const Json lock = instance.value("library", Json::object());
    if (!lock.is_object() || lock.value("id", "").empty() ||
        lock.value("version", "").empty() || lock.value("digest", "").empty()) {
        problems.push_back({{"code", "contract.unlocked_library"},
                            {"message", "an instance must pin its library id, version "
                                        "and digest"}});
    }
    if (!instance.contains("bindings") || !instance["bindings"].is_object()) {
        problems.push_back({{"code", "contract.missing_bindings"},
                            {"message", "an instance must carry its port bindings"}});
    }
    if (!instance.contains("capabilities") || !instance["capabilities"].is_object()) {
        problems.push_back({{"code", "contract.missing_capabilities"},
                            {"message", "an instance must say which capabilities it "
                                        "was placed under"}});
    }
    if (!instance.contains("provenance")) {
        problems.push_back({{"code", "contract.missing_provenance"},
                            {"message", "an instance must carry its provenance"}});
    } else {
        const Json provenance = CheckProvenance(instance["provenance"]);
        if (!provenance.value("ok", false)) {
            problems.push_back(provenance["refusal"]);
        }
    }
    if (!problems.empty()) {
        return {{"schema", kContractSchema},
                {"ok", false},
                {"problems", problems},
                {"refusal", {{"code", "contract.incomplete"},
                             {"message", "the instance does not satisfy the component "
                                         "contract"},
                             {"problems", problems}}}};
    }
    return {{"schema", kContractSchema},
            {"ok", true},
            {"instance", instance.value("id", "")},
            {"library",
             {{"id", lock.value("id", "")},
              {"version", lock.value("version", "")},
              {"digest", lock.value("digest", "")}}},
            {"note", "identity, library lock, bindings, capabilities and provenance "
                     "are all present"}};
}

}  // namespace sigflow::graph_edit
