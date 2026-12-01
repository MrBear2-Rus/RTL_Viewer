#include "graph_edit/u2_capability.h"

#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

struct Entry {
    const char* id;
    const char* state;
    const char* requires_proof;
    const char* evidence;
    const char* note;
};

const Entry kTable[] = {
    {"memory-lowering", "open", "",
     "u2_lower.cpp: memory_collect/dff/share/bram/map, then the graph is rebuilt",
     "a memory cell becomes registers, a read mux and a write decoder in the graph the "
     "editor holds"},
    {"enable-reset", "open", "",
     "u2_lower.cpp: opt_dff, then the graph is rebuilt",
     "a flop whose D is a mux on an enable or reset becomes $dffe/$adffe"},
    {"fsm-extract", "analysis_only", "",
     "u2_fsm.cpp: fsm_detect/extract/export -origenc, KISS2 parsed",
     "FSMs are exported and reported; the editable graph is deliberately untouched"},
    {"fsm-recode", "analysis_only", "",
     "u2_pipeline.cpp: fsm_detect/extract/opt/recode as a reference pipeline",
     "re-encoding is measured as a reference pipeline, not applied to the graph"},
    {"process-lowering", "open", "",
     "the frozen pass list includes proc; u2_proclower_test proves the structures",
     "processes become muxes and registers before the graph is built"},
    {"flatten", "open", "",
     "u2_hierarchy.cpp: flatten -noscopeinfo <top>/*, hierarchy state reported",
     "flatten is available and the report says a definition-level edit has nowhere to "
     "attach afterwards"},
    {"techmap", "refused_by_design", "",
     "u2_provenance.cpp classifies techmap as unsupported",
     "technology mapping is outside the declared edit range, and a mapped cell stays "
     "opaque rather than being treated as precisely editable"},
    {"retiming", "not_implemented", "state mapping",
     "no implementation: a retiming moves state elements between cycles",
     "a retiming changes which state corresponds to which source state; until a "
     "state-mapping proof exists it stays closed, and the refusal names that proof"},
};

const Entry* Find(const std::string& id) {
    for (const auto& entry : kTable) {
        if (id == entry.id) return &entry;
    }
    return nullptr;
}

Json ToJson(const Entry& entry) {
    Json item = {{"id", entry.id},
                 {"state", entry.state},
                 {"evidence", entry.evidence},
                 {"note", entry.note}};
    if (*entry.requires_proof != '\0') item["required_proof"] = entry.requires_proof;
    return item;
}

}  // namespace

Json TransformationCapabilities() {
    Json items = Json::array();
    Json counts = {{"open", 0}, {"analysis_only", 0}, {"not_implemented", 0},
                   {"refused_by_design", 0}};
    for (const auto& entry : kTable) {
        items.push_back(ToJson(entry));
        counts[entry.state] = counts.value(entry.state, 0) + 1;
    }
    return {{"schema", kCapabilitySchema},
            {"ok", true},
            {"transformations", items},
            {"counts", counts},
            {"note", "a transformation is either available with evidence, or closed "
                     "with the proof it would need: there is no 'partially available' "
                     "state"}};
}

Json CheckTransformationAllowed(const std::string& transformation) {
    const Entry* entry = Find(transformation);
    if (entry == nullptr) {
        return {{"schema", kCapabilitySchema},
                {"ok", false},
                {"refusal", {{"code", "capability.unknown"},
                             {"message", "'" + transformation + "' is not a declared "
                                         "transformation"}}}};
    }
    const std::string state = entry->state;
    if (state == "open") {
        return {{"schema", kCapabilitySchema},
                {"ok", true},
                {"transformation", transformation},
                {"state", state},
                {"evidence", entry->evidence}};
    }
    Json refusal = {{"code", state == "analysis_only" ? "capability.analysis_only"
                                                     : "capability.not_implemented"},
                    {"message", std::string(entry->note)},
                    {"state", state},
                    {"evidence", entry->evidence}};
    if (*entry->requires_proof != '\0') {
        refusal["required_proof"] = entry->requires_proof;
    }
    return {{"schema", kCapabilitySchema},
            {"ok", false},
            {"transformation", transformation},
            {"refusal", refusal}};
}

}  // namespace sigflow::graph_edit
