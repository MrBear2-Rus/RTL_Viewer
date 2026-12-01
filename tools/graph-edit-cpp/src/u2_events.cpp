#include "graph_edit/u2_events.h"

#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "graph_edit/u2_evidence.h"
#include "source_map.h"

namespace sigflow::graph_edit {
namespace {

const std::vector<std::string>& Kinds() {
    static const std::vector<std::string> kinds = {
        "create", "rename", "clone", "merge", "split", "rewrite",
        "lower",  "eliminate", "alias", "pack", "unpack", "unknown"};
    return kinds;
}

const std::set<std::string>& Tiers() {
    // U4.2: the ladder is the only set of tiers an event may claim.
    static const std::set<std::string> tiers = {"site_event", "pass_json",
                                                "final_src", "similarity",
                                                "unknown"};
    return tiers;
}

std::string Text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

Json Problem(const std::string& code, const std::string& message) {
    return {{"code", code}, {"message", message}};
}

}  // namespace

Json EventKinds() {
    Json kinds = Json::array();
    for (const auto& kind : Kinds()) kinds.push_back(kind);
    return kinds;
}

bool IsEventKind(const std::string& kind) {
    return std::find(Kinds().begin(), Kinds().end(), kind) != Kinds().end();
}

Json ValidateEvent(const TransformEvent& event) {
    Json problems = Json::array();
    if (!IsEventKind(event.kind)) {
        problems.push_back(Problem("event.unknown_kind",
                                   "'" + event.kind + "' is not one of the twelve "
                                   "declared event kinds"));
    }
    if (!Tiers().count(event.evidence_tier)) {
        problems.push_back(Problem("event.bad_tier",
                                   "the evidence tier '" + event.evidence_tier +
                                   "' is not on the evidence ladder "
                                   "(site_event/pass_json/final_src/similarity/"
                                   "unknown)"));
    }
    if (event.evidence_tier == "unknown" && !event.bit_map.empty()) {
        // The rule that keeps this honest: evidence that cannot locate anything may
        // not carry a bit-level claim.
        problems.push_back(Problem("event.claim_outruns_evidence",
                                   "an event with unknown evidence may not carry a bit "
                                   "map"));
    }
    if (event.kind != "unknown" && event.inputs.empty() && event.outputs.empty()) {
        problems.push_back(Problem("event.empty",
                                   "a non-unknown event must name at least one input or "
                                   "output object"));
    }
    for (const auto& item : event.bit_map) {
        if (!item.is_object() || !item.contains("from") || !item.contains("to")) {
            problems.push_back(Problem("event.bad_bit_map",
                                       "a bit map entry needs 'from' and 'to'"));
            break;
        }
    }
    return {{"ok", problems.empty()}, {"problems", problems}};
}

Json MakeEvent(const TransformEvent& event) {
    const Json validation = ValidateEvent(event);
    if (!validation.value("ok", false)) {
        return {{"schema", kEventSchema},
                {"ok", false},
                {"problems", validation["problems"]}};
    }
    Json record = {{"schema", kEventSchema},
                   {"kind", event.kind},
                   {"pass", event.pass},
                   {"rule", event.rule},
                   {"revision", event.revision},
                   {"revision_id", event.revision_id},
                   {"config", event.config},
                   {"inputs", event.inputs},
                   {"outputs", event.outputs},
                   {"bit_map", event.bit_map},
                   {"evidence", {{"tier", event.evidence_tier},
                                 {"detail", event.evidence_detail}}},
                   {"note", event.note},
                   // U4.2: only a site event is complete; anything else is inferred.
                   {"complete", event.evidence_tier == "site_event"},
                   {"inferred", event.evidence_tier != "site_event"},
                   {"ok", true}};
    record["digest"] = EventDigest(record);
    return record;
}

std::string EventDigest(const Json& event) {
    Json payload = event;
    payload.erase("digest");
    payload.erase("ok");
    return sigflow::sync::Sha256Hex(payload.dump());
}

std::string EventsDigest(const Json& events) {
    return sigflow::sync::Sha256Hex(events.dump());
}

Json EventsFromReplay(const Json& replay_report, int revision,
                      const std::string& revision_id, const std::string& config) {
    Json events = Json::array();
    for (const auto& step : replay_report.value("steps", Json::array())) {
        if (!step.is_object()) continue;
        const std::string event = step.value("event", "");
        if (event == "base" || event == "unchanged" || event.empty()) continue;
        TransformEvent record;
        // A replay proves cell identity, so `created`/`eliminated` are exactly what it
        // can say; mixed changes are a `rewrite` at the same evidence level.
        if (event == "created") record.kind = "create";
        else if (event == "eliminated") record.kind = "eliminate";
        else if (event == "rewritten") record.kind = "rewrite";
        else record.kind = "unknown";
        record.pass = step.value("pass", "");
        record.rule = step.value("family", "");
        record.revision = revision;
        record.revision_id = revision_id;
        record.config = config;
        record.inputs = step.value("removed", Json::array());
        record.outputs = step.value("added", Json::array());
        // A per-pass diff is auxiliary evidence: it says what changed, not why.
        record.evidence_tier = "pass_json";
        record.evidence_detail = "per-pass replay step " +
                                 std::to_string(step.value("index", 0));
        record.note = "bit maps are empty: a replay proves which cells exist after a "
                      "pass, not which source bits they carry";
        events.push_back(MakeEvent(record));
    }
    return events;
}

Json EventsFromDraft(const Json& draft, const std::string& revision_id,
                     const std::string& config) {
    Json events = Json::array();
    for (const auto& op : draft.value("ops", Json::array())) {
        if (!op.is_object()) continue;
        const Json intent = op.value("intent", Json::object());
        const Json effect = op.value("effect", Json::object());
        const std::string kind = intent.value("kind", "");
        TransformEvent record;
        // The intent family maps to the event kind the user's declaration justifies.
        if (kind == "connect" || kind == "disconnect") record.kind = "rewrite";
        else if (kind == "add_instance" || kind == "add_module" ||
                 kind == "add_port" || kind == "author_module" ||
                 kind == "place_component")
            record.kind = "create";
        else if (kind == "delete_instance" || kind == "delete_port" ||
                 kind == "delete_module")
            record.kind = "eliminate";
        else if (kind == "set_param") record.kind = "rewrite";
        else if (kind == "replace_operator") record.kind = "rewrite";
        else record.kind = "unknown";
        record.pass.clear();
        record.rule = kind;
        record.revision = op.value("revision", 0);
        record.revision_id = revision_id;
        record.config = config;
        for (const char* key : {"instance", "def", "cell", "port", "obj"}) {
            const std::string value = effect.contains(key) && effect[key].is_string()
                                          ? effect[key].get<std::string>() : std::string();
            if (!value.empty()) record.outputs.push_back(value);
        }
        for (const char* key : {"owner", "src_owner"}) {
            const Json args = intent.value("args", Json::object());
            if (args.is_object() && args.contains(key) && args[key].is_string()) {
                record.inputs.push_back(args[key]);
            }
        }
        // A connect rewires a pin: that IS a bit-level claim, and the effect's pins are
        // the evidence for it.
        if (kind == "connect" || kind == "disconnect") {
            Json mapping = {{"from", Json::array()}, {"to", Json::array()}};
            for (const char* key : {"pin", "src_pin"}) {
                const std::string pin = effect.contains(key) && effect[key].is_string()
                                            ? effect[key].get<std::string>()
                                            : std::string();
                if (!pin.empty()) mapping["from"].push_back(pin);
            }
            for (const char* key : {"bits", "net_ids"}) {
                if (effect.contains(key) && effect[key].is_array()) {
                    mapping["to"] = effect[key];
                }
            }
            mapping["note"] = "the declared pin rewiring";
            record.bit_map.push_back(mapping);
        }
        // The applied operation is emitted where the edit happened.
        record.evidence_tier = "site_event";
        record.evidence_detail = "the applied operation's declaration (op " +
                                 op.value("op_id", std::string()) + ")";
        record.note = "the event records what the user declared, not a synthesis "
                      "transformation";
        events.push_back(MakeEvent(record));
    }
    return events;
}

}  // namespace sigflow::graph_edit
