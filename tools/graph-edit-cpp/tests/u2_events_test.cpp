// U4.1: the transformation event model.  Twelve kinds, layered evidence, and the rule
// that an event may not claim more than its evidence.
#include <cstdio>
#include <string>

#include "graph_edit/u2_events.h"

using sigflow::graph_edit::EventDigest;
using sigflow::graph_edit::EventKinds;
using sigflow::graph_edit::EventsDigest;
using sigflow::graph_edit::EventsFromDraft;
using sigflow::graph_edit::EventsFromReplay;
using sigflow::graph_edit::IsEventKind;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::MakeEvent;
using sigflow::graph_edit::TransformEvent;
using sigflow::graph_edit::ValidateEvent;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

TransformEvent Base(const std::string& kind) {
    TransformEvent event;
    event.kind = kind;
    event.pass = "opt_clean";
    event.rule = "opt_clean";
    event.revision = 3;
    event.revision_id = "rev-3";
    event.config = "default";
    event.outputs = Json::array({"cell:1"});
    event.evidence_tier = "pass_json";
    event.evidence_detail = "replay step 3";
    return event;
}

}  // namespace

int main() {
    try {
        // (a) the twelve kinds are declared and recognised.
        {
            const Json kinds = EventKinds();
            Check(kinds.size() == 12, "u4.1/events: twelve event kinds", kinds.dump());
            bool all = true;
            for (const char* kind : {"create", "rename", "clone", "merge", "split",
                                     "rewrite", "lower", "eliminate", "alias", "pack",
                                     "unpack", "unknown"}) {
                if (!IsEventKind(kind)) all = false;
            }
            Check(all, "u4.1/events: every listed kind is accepted");
            Check(!IsEventKind("teleport"), "u4.1/events: an undeclared kind is rejected");
        }
        // (b) a well-formed event is built with a digest.
        {
            const Json event = MakeEvent(Base("eliminate"));
            Check(event.value("ok", false), "u4.1/events: a valid event is built",
                  event.dump().substr(0, 200));
            Check(event.value("digest", "") == EventDigest(event),
                  "u4.1/events: the digest covers the record");
            Check(event["evidence"].value("tier", "") == "pass_json",
                  "u4.1/events: the evidence tier is carried");
            Check(event.value("revision", 0) == 3 &&
                      event.value("revision_id", "") == "rev-3",
                  "u4.1/events: revision and revision id are carried");
        }
        // (c) validation refusals: unknown kind, bad tier, claim outrunning evidence.
        {
            TransformEvent unknown_kind = Base("teleport");
            const Json refused = MakeEvent(unknown_kind);
            Check(!refused.value("ok", true),
                  "u4.1/events: an undeclared kind is refused");
            bool named = false;
            for (const auto& problem : refused["problems"]) {
                if (problem.value("code", "") == "event.unknown_kind") named = true;
            }
            Check(named, "u4.1/events: the refusal names the kind problem",
                  refused["problems"].dump());

            TransformEvent bad_tier = Base("create");
            bad_tier.evidence_tier = "guess";
            Check(!MakeEvent(bad_tier).value("ok", true),
                  "u4.1/events: an undeclared evidence tier is refused");

            TransformEvent outrun = Base("create");
            outrun.evidence_tier = "unknown";
            outrun.bit_map = Json::array({{{"from", Json::array({"b0"})},
                                          {"to", Json::array({"n1"})}}});
            const Json outran = MakeEvent(outrun);
            Check(!outran.value("ok", true),
                  "u4.1/events: unknown evidence may not carry a bit map",
                  outran["problems"].dump());
            bool outran_named = false;
            for (const auto& problem : outran["problems"]) {
                if (problem.value("code", "") == "event.claim_outruns_evidence")
                    outran_named = true;
            }
            Check(outran_named, "u4.1/events: the outrun problem is named");

            TransformEvent empty = Base("create");
            empty.outputs = Json::array();
            Check(!MakeEvent(empty).value("ok", true),
                  "u4.1/events: a non-unknown event with no objects is refused");

            TransformEvent unknown_ok = Base("unknown");
            unknown_ok.outputs = Json::array();
            unknown_ok.evidence_tier = "unknown";
            Check(MakeEvent(unknown_ok).value("ok", false),
                  "u4.1/events: an unknown event may have no objects");
        }
        // (d) replay gives create/eliminate events with pass evidence and no bit map.
        {
            Json steps = Json::array();
            steps.push_back({{"index", 3}, {"pass", "opt_clean"}, {"family", "opt_clean"},
                             {"event", "eliminated"}, {"removed", Json::array({"top.$and"})},
                             {"added", Json::array()}});
            steps.push_back({{"index", 4}, {"pass", "opt_merge"}, {"family", "opt_merge"},
                             {"event", "created"}, {"added", Json::array({"top.$mux"})},
                             {"removed", Json::array()}});
            steps.push_back({{"index", 5}, {"pass", "opt_merge"}, {"family", "opt_merge"},
                             {"event", "unchanged"}, {"added", Json::array()},
                             {"removed", Json::array()}});
            Json report = {{"steps", steps}};
            const Json events = EventsFromReplay(report, 7, "rev-7", "default");
            Check(events.size() == 2,
                  "u4.1/events: unchanged steps produce no event",
                  std::to_string(events.size()));
            Check(events[0].value("kind", "") == "eliminate" &&
                      events[0].value("pass", "") == "opt_clean",
                  "u4.1/events: a removed cell is an eliminate with its pass",
                  events[0].dump().substr(0, 200));
            Check(events[0]["inputs"].size() == 1 &&
                      events[0]["inputs"][0].get<std::string>() == "top.$and",
                  "u4.1/events: the input object is the removed cell");
            Check(events[1].value("kind", "") == "create",
                  "u4.1/events: an added cell is a create event");
            Check(events[0]["evidence"].value("tier", "") == "pass_json",
                  "u4.1/events: replay evidence is pass_json");
            Check(events[0].value("inferred", false) &&
                      !events[0].value("complete", true),
                  "u4.2/evidence: a replay diff is inferred, not a complete event");
            Check(events[0]["bit_map"].empty(),
                  "u4.1/events: a replay event claims no bit map",
                  events[0]["bit_map"].dump());
            Check(events[0].value("note", "").find("bit maps are empty") !=
                      std::string::npos,
                  "u4.1/events: the event says why the bit map is empty");
            const Json again = EventsFromReplay(report, 7, "rev-7", "default");
            Check(EventsDigest(again) == EventsDigest(events),
                  "u4.1/events: replay events are deterministic");
        }
        // (e) a draft's operations become declared events with a pin bit map.
        {
            Json draft = {{"schema", "sigflow.sgraph-draft/1"}, {"ops", Json::array()}};
            draft["ops"].push_back({{"op_id", "op1"}, {"revision", 2},
                                    {"intent", {{"kind", "connect"},
                                                {"args", {{"owner", "i1"},
                                                          {"src_owner", "i2"}}}}},
                                    {"effect", {{"owner_name", "u1"}, {"pin", "d"},
                                                {"src_name", "u2"}, {"src_pin", "y"},
                                                {"bits", Json::array({"b7"})}}}});
            draft["ops"].push_back({{"op_id", "op2"}, {"revision", 3},
                                    {"intent", {{"kind", "add_instance"}}},
                                    {"effect", {{"instance", "i9"}, {"name", "u9"}}}});
            const Json events = EventsFromDraft(draft, "rev-3", "default");
            Check(events.size() == 2, "u4.1/events: one event per operation",
                  std::to_string(events.size()));
            Check(events[0].value("kind", "") == "rewrite",
                  "u4.1/events: a connect is a rewrite event");
            Check(events[0]["bit_map"].size() == 1,
                  "u4.1/events: a connect carries the declared pin bit map",
                  events[0]["bit_map"].dump());
            Check(events[0]["evidence"].value("tier", "") == "site_event",
                  "u4.2/evidence: an edit is emitted at the transformation site");
            Check(events[0].value("complete", false) &&
                      !events[0].value("inferred", true),
                  "u4.2/evidence: a site event is a complete event");
            Check(events[0].value("revision", 0) == 2 &&
                      events[0].value("pass", "x").empty(),
                  "u4.1/events: an edit event has a revision and no pass");
            Check(events[1].value("kind", "") == "create",
                  "u4.1/events: an added instance is a create event");
            bool named = false;
            for (const auto& output : events[1]["outputs"]) {
                if (output.get<std::string>() == "i9") named = true;
            }
            Check(named, "u4.1/events: the created instance is its output object",
                  events[1]["outputs"].dump());
        }
        // (f) an intent kind outside the declared families is `unknown`, not guessed.
        {
            Json draft = {{"ops", Json::array()}};
            draft["ops"].push_back({{"op_id", "op3"}, {"revision", 1},
                                    {"intent", {{"kind", "teleport"}}},
                                    {"effect", {{"instance", "i1"}}}});
            const Json events = EventsFromDraft(draft, "rev-1", "default");
            Check(events.size() == 1 && events[0].value("kind", "") == "unknown",
                  "u4.1/events: an undeclared intent kind becomes unknown",
                  events[0].dump().substr(0, 160));
        }
        // (g) validation is usable on its own.
        {
            const Json ok = ValidateEvent(Base("lower"));
            Check(ok.value("ok", false) && ok["problems"].empty(),
                  "u4.1/events: a valid event validates cleanly");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_events_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_events_test passed\n");
    return 0;
}
