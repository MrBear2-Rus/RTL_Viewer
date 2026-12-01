#include "graph_edit/u9_deps.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace sigflow::graph_edit {
namespace {

Json Refusal(const std::string& code, const std::string& message) {
    return {{"schema", kDepsSchema}, {"ok", false},
            {"refusal", {{"code", code}, {"message", message}}}};
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

// The map-shaped kinds, and which stages a change in them reaches.
struct Kind {
    const char* name;
    bool reaches_parse;
    bool reaches_elaborate;
    bool reaches_synth;
    bool reaches_proof;
    bool reaches_layout;
};

const Kind kKinds[] = {
    // A file change is textual: it may change anything downstream of parsing.
    {"files", true, true, true, true, false},
    // An include or a macro reaches the preprocessor, which is before parsing.
    {"includes", true, true, true, true, false},
    {"macros", true, true, true, true, false},
    // A parameter changes elaboration and may change the netlist shape.
    {"params", false, true, true, true, false},
    // A definition or an instance changes elaboration only.
    {"definitions", false, true, true, true, false},
    {"instances", false, true, true, true, false},
    // An expression changes elaboration of one definition.
    {"expressions", false, true, true, true, false},
    // A pass list changes the synthesis pipeline alone.
    {"passes", false, false, true, true, false},
    // A proof binding invalidates the proof; the graph survives.
    {"proof", false, false, false, true, false},
    // Layout is view state: it invalidates nothing but itself.
    {"layout", false, false, false, false, true},
};

const Kind* FindKind(const std::string& name) {
    for (const auto& kind : kKinds) {
        if (name == kind.name) return &kind;
    }
    return nullptr;
}

// Flattens a dependency record into kind -> key -> value.
std::map<std::string, std::map<std::string, std::string>> Flatten(const Json& record,
                                                                  Json* unknown) {
    std::map<std::string, std::map<std::string, std::string>> flat;
    if (!record.is_object()) return flat;
    for (const auto& item : record.items()) {
        const Kind* kind = FindKind(item.key());
        if (kind == nullptr) {
            // An unknown dependency kind cannot be reasoned about, so it is reported and the
            // decision will fall back to a full rebuild.
            if (unknown != nullptr) unknown->push_back(item.key());
            continue;
        }
        const Json& value = item.value();
        if (value.is_object()) {
            for (const auto& entry : value.items()) {
                flat[item.key()][entry.key()] = Text(entry.value());
            }
        } else if (value.is_array()) {
            // A list (passes) is a value in itself: order matters.
            flat[item.key()]["<list>"] = value.dump();
        } else {
            flat[item.key()]["<value>"] = Text(value);
        }
    }
    return flat;
}

}  // namespace

Json DependencyKinds() {
    Json kinds = Json::array();
    for (const auto& kind : kKinds) {
        kinds.push_back({{"name", kind.name},
                         {"reaches", {{"parse", kind.reaches_parse},
                                      {"elaborate", kind.reaches_elaborate},
                                      {"synth", kind.reaches_synth},
                                      {"proof", kind.reaches_proof},
                                      {"layout", kind.reaches_layout}}}});
    }
    return {{"schema", kDepsSchema},
            {"ok", true},
            {"kinds", kinds},
            {"counts", {{"kinds", kinds.size()}}},
            {"note", "each kind names the stages a change in it reaches; a kind that is "
                     "missing from this list cannot be reasoned about, so the plan falls "
                     "back to a full rebuild"}};
}

Json NormaliseDependencies(const Json& record) {
    if (!record.is_object()) {
        return Refusal("deps.bad_record", "a dependency record must be an object");
    }
    Json unknown = Json::array();
    const auto flat = Flatten(record, &unknown);
    Json normalised = Json::object();
    int entries = 0;
    for (const auto& kind : flat) {
        Json fields = Json::object();
        for (const auto& field : kind.second) {
            fields[field.first] = field.second;
            ++entries;
        }
        normalised[kind.first] = fields;
    }
    return {{"schema", kDepsSchema},
            {"ok", true},
            {"dependencies", normalised},
            {"unknown", unknown},
            {"counts", {{"kinds", flat.size()}, {"entries", entries}}}};
}

Json PlanIncremental(const Json& previous, const Json& current) {
    if (!previous.is_object() || !current.is_object()) {
        return Refusal("deps.bad_record", "both records must be objects");
    }
    Json unknown_previous = Json::array();
    Json unknown_current = Json::array();
    const auto before = Flatten(previous, &unknown_previous);
    const auto after = Flatten(current, &unknown_current);

    Json changed = Json::array();
    bool reuse_parse = true;
    bool reuse_elaborate = true;
    bool reuse_synth = true;
    bool reuse_proof = true;
    bool reuse_layout = true;

    std::set<std::string> kinds;
    for (const auto& kind : before) kinds.insert(kind.first);
    for (const auto& kind : after) kinds.insert(kind.first);
    for (const auto& name : kinds) {
        const Kind* kind = FindKind(name);
        if (kind == nullptr) continue;
        const auto old_fields = before.find(name);
        const auto new_fields = after.find(name);
        const std::map<std::string, std::string> empty;
        const auto& before_fields = old_fields == before.end() ? empty : old_fields->second;
        const auto& after_fields = new_fields == after.end() ? empty : new_fields->second;
        Json differences = Json::array();
        std::set<std::string> keys;
        for (const auto& field : before_fields) keys.insert(field.first);
        for (const auto& field : after_fields) keys.insert(field.first);
        for (const auto& key : keys) {
            const auto old_value = before_fields.find(key);
            const auto new_value = after_fields.find(key);
            const std::string old_text =
                old_value == before_fields.end() ? std::string() : old_value->second;
            const std::string new_text =
                new_value == after_fields.end() ? std::string() : new_value->second;
            if (old_text == new_text) continue;
            differences.push_back({{"key", key},
                                   {"before", old_text.substr(0, 32)},
                                   {"after", new_text.substr(0, 32)}});
        }
        if (differences.empty()) continue;
        changed.push_back({{"kind", name}, {"count", static_cast<int>(differences.size())},
                           {"changes", differences}});
        if (kind->reaches_parse) reuse_parse = false;
        if (kind->reaches_elaborate) reuse_elaborate = false;
        if (kind->reaches_synth) reuse_synth = false;
        if (kind->reaches_proof) reuse_proof = false;
        if (kind->reaches_layout) reuse_layout = false;
    }

    // An unknown kind on either side makes every stage unreusable: the point of the
    // dependency graph is that it can *prove* scope, and it cannot prove this.
    const bool uncertain = !unknown_previous.empty() || !unknown_current.empty();
    if (uncertain) {
        reuse_parse = false;
        reuse_elaborate = false;
        reuse_synth = false;
        reuse_proof = false;
        reuse_layout = false;
    }

    std::string decision = "full";
    if (changed.empty() && !uncertain) {
        decision = "no_change";
    } else if (!reuse_parse) {
        // Parsing is the first stage: if it has to run again, nothing downstream can be
        // reused, whatever else the dependency graph says.
        decision = "full";
    } else if (reuse_synth && !reuse_layout) {
        decision = "layout_only";
    } else if (!reuse_elaborate) {
        decision = "source_local";
    } else if (!reuse_synth) {
        decision = "synth_only";
    }

    Json recompute = Json::array();
    if (!reuse_parse) recompute.push_back("parse");
    if (!reuse_elaborate) recompute.push_back("elaborate");
    if (!reuse_synth) recompute.push_back("synth");
    if (!reuse_proof) recompute.push_back("proof");
    if (!reuse_layout) recompute.push_back("layout");

    const bool reduced = decision != "full" && decision != "no_change" &&
                         recompute.size() < 5;
    return {{"schema", kDepsSchema},
            {"ok", true},
            {"decision", decision},
            {"changed", changed},
            {"unknown_kinds", {{"count", static_cast<int>(unknown_previous.size() +
                                                          unknown_current.size())},
                               {"previous", unknown_previous},
                               {"current", unknown_current}}},
            {"uncertain", uncertain},
            {"reuse", {{"parse", reuse_parse},
                       {"elaborate", reuse_elaborate},
                       {"synth", reuse_synth},
                       {"proof", reuse_proof},
                       {"layout", reuse_layout}}},
            {"recompute", recompute},
            {"optimised", reduced},
            {"bookkeeping_only", !reduced},
            {"counts", {{"changed_kinds", changed.size()},
                        {"recompute_stages", recompute.size()}}},
            {"note", uncertain
                         ? "an unknown dependency kind was recorded, so nothing can be "
                           "reused: a full rebuild is the only sound choice"
                         : reduced
                               ? "the changed kinds reach only the listed stages, so the "
                                 "rest is reused"
                               : "nothing was saved; this decision is bookkeeping, not an "
                                 "optimisation"}};
}

}  // namespace sigflow::graph_edit
