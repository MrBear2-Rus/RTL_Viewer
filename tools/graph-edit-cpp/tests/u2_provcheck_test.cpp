// U4.6: the provenance acceptance set.  Known truth compared against observed events,
// with precision/coverage measured and tampering/degradation caught.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "graph_edit/u2_events.h"
#include "graph_edit/u2_provcheck.h"
#include "graph_edit/u2_replay.h"

using sigflow::graph_edit::CheckEventIntegrity;
using sigflow::graph_edit::CompareToKnownTruth;
using sigflow::graph_edit::EventDigest;
using sigflow::graph_edit::EventsFromReplay;
using sigflow::graph_edit::Json;
using sigflow::graph_edit::ReplayPasses;
using sigflow::graph_edit::ScenarioNames;
using sigflow::graph_edit::ScenarioTruth;

namespace {

namespace fs = std::filesystem;

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

bool Write(const fs::path& path, const std::string& text) {
    std::error_code error;
    fs::create_directories(path.parent_path(), error);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    return static_cast<bool>(output);
}

// A design where opt_clean has something to remove: `unused` feeds nothing.
const char* kDesign = R"verilog(module top(input a, input b, output y);
  wire used;
  wire unused;
  assign used = a & b;
  assign unused = a | b;
  assign y = used;
endmodule
)verilog";

const char* kConfig = R"json({
  "schema": "sigflow.sgraph-project/1",
  "files": ["rtl/design.v"],
  "top": "top",
  "language": "verilog-2005",
  "device": "generic",
  "libraries": ["builtin:yosys"],
  "primitives": ["builtin:generic"],
  "includes": [],
  "defines": [],
  "params": {},
  "synth": {"id": "hier-proc-optclean"}
})json";

Json Event(const std::string& pass, const std::string& kind,
           const std::string& tier = "pass_json") {
  Json event = {{"kind", kind}, {"pass", pass}, {"rule", pass},
                {"revision", 4}, {"revision_id", "rev-4"}, {"config", "default"},
                {"inputs", Json::array()}, {"outputs", Json::array({"c1"})},
                {"bit_map", Json::array()}, {"note", ""},
                {"evidence", {{"tier", tier}, {"detail", "replay step 3"}}}};
  event["digest"] = EventDigest(event);
  return event;
}

}  // namespace

int main() {
    try {
        // (a) the scenario set is declared with a known truth each.
        {
            const Json names = ScenarioNames();
            Check(names.size() == 4, "u4.6/prov: four scenarios", names.dump());
            for (const auto& name : names) {
                const Json truth = ScenarioTruth(name.get<std::string>());
                if (truth.value("expected", Json::array()).empty()) {
                    Check(false, "u4.6/prov: scenario " + name.get<std::string>() +
                                     " has a truth");
                }
            }
            Check(true, "u4.6/prov: every scenario carries an expected event");
            Check(!ScenarioTruth("teleport").value("ok", true),
                  "u4.6/prov: an unknown scenario is refused");
        }
        // (b) an exact match is proved, with coverage and precision both 1.
        {
            const Json truth =
                {{"expected", Json::array({{{"pass", "opt_clean"}, {"kind", "eliminate"}}})}};
            Json events = Json::array({Event("opt_clean", "eliminate")});
            const Json report = CompareToKnownTruth(events, truth);
            Check(report.value("verdict", "") == "proved",
                  "u4.6/prov: an exact match is proved", report.dump().substr(0, 200));
            Check(report.value("coverage", 0.0) == 1.0 &&
                      report.value("precision", 0.0) == 1.0,
                  "u4.6/prov: coverage and precision are both one");
            Check(report["refusal"].is_null(), "u4.6/prov: a proof has no refusal");
        }
        // (c) a missing event degrades the coverage, it does not pass.
        {
            const Json truth = {{"expected", Json::array({{{"pass", "opt_clean"},
                                                           {"kind", "eliminate"}},
                                                          {{"pass", "opt_merge"},
                                                           {"kind", "merge"}}})}};
            Json events = Json::array({Event("opt_clean", "eliminate")});
            const Json report = CompareToKnownTruth(events, truth);
            Check(report.value("verdict", "") == "degraded",
                  "u4.6/prov: a missing event degrades", report.dump().substr(0, 200));
            Check(report.value("coverage", 1.0) < 1.0,
                  "u4.6/prov: the coverage reports the gap",
                  std::to_string(report.value("coverage", 1.0)));
            Check(report["missing"].size() == 1,
                  "u4.6/prov: the missing event is named", report["missing"].dump());
        }
        // (d) unknown events lower precision and are never counted as success.
        {
            const Json truth = {{"expected", Json::array({{{"pass", "opt_clean"},
                                                           {"kind", "eliminate"}}})}};
            Json events = Json::array({Event("opt_clean", "eliminate"),
                                       Event("", "unknown")});
            const Json report = CompareToKnownTruth(events, truth);
            Check(report.value("verdict", "") == "degraded",
                  "u4.6/prov: an unknown event degrades the verdict",
                  report.dump().substr(0, 220));
            Check(report.value("unknown", 0) == 1 &&
                      report.value("unknown_share", 0.0) > 0.0,
                  "u4.6/prov: the unknown share is measured");
            Json all_unknown = Json::array({Event("", "unknown"), Event("", "unknown")});
            const Json useless = CompareToKnownTruth(all_unknown, truth);
            Check(useless.value("verdict", "") == "failed",
                  "u4.6/prov: an all-unknown set is a failure, not a success",
                  useless.dump().substr(0, 200));
        }
        // (e) integrity: a tampered digest is a problem, a missing tier is a degrade.
        {
            Json good = Event("opt_clean", "eliminate");
            Json tampered = good;
            tampered["kind"] = "create";        // the digest no longer matches
            Json no_tier = Event("opt_clean", "eliminate", "unknown");
            Json missing_digest = Event("opt_clean", "eliminate");
            missing_digest.erase("digest");
            Json events = Json::array({good, tampered, no_tier, missing_digest});
            const Json integrity = CheckEventIntegrity(events, "rev-4");
            Check(!integrity.value("ok", true),
                  "u4.6/prov: a tampered digest fails the integrity check");
            bool tampered_named = false;
            for (const auto& problem : integrity["problems"]) {
                if (problem.value("code", "") == "prov.tampered") tampered_named = true;
            }
            Check(tampered_named, "u4.6/prov: the tampering is named",
                  integrity["problems"].dump().substr(0, 240));
            bool degraded_named = false;
            for (const auto& item : integrity["degraded"]) {
                if (item.value("code", "") == "prov.no_evidence" ||
                    item.value("code", "") == "prov.no_digest") {
                    degraded_named = true;
                }
            }
            Check(degraded_named, "u4.6/prov: missing evidence or digest is degraded",
                  integrity["degraded"].dump().substr(0, 240));
            Check(integrity.value("checked", 0) == 4,
                  "u4.6/prov: every event is checked",
                  std::to_string(integrity.value("checked", 0)));
        }
        // (f) an old revision is refused by name.
        {
            Json event = Event("opt_clean", "eliminate");
            event["revision_id"] = "rev-1";
            event["digest"] = EventDigest(event);
            const Json integrity = CheckEventIntegrity(Json::array({event}), "rev-9");
            bool old = false;
            for (const auto& problem : integrity["problems"]) {
                if (problem.value("code", "") == "prov.old_revision") old = true;
            }
            Check(old, "u4.6/prov: an event from another revision is reported",
                  integrity["problems"].dump());
        }
        // (g) real replay: an unused wire is removed by opt_clean, and that event
        //     matches the known truth for this scenario.
        {
            const fs::path root = fs::temp_directory_path() / "sigflow-u2-provcheck";
            std::error_code ignored;
            fs::remove_all(root, ignored);
            Check(Write(root / "rtl/design.v", kDesign) &&
                      Write(root / "design.json", kConfig),
                  "u4.6/prov: the acceptance design is written");
            const Json replay = ReplayPasses((root / "design.json").string());
            Check(replay.value("ok", false), "u4.6/prov: the replay runs",
                  replay.value("refusal", Json::object()).dump());
            const Json events = EventsFromReplay(replay, 4, "rev-4", "default");
            Check(!events.empty(), "u4.6/prov: the replay produced events",
                  std::to_string(events.size()));
            // The truth for this design: opt_clean eliminates the unused wire.
            Json truth = {{"expected", Json::array({{{"pass", "opt_clean"},
                                                     {"kind", "eliminate"}}})}};
            const Json report = CompareToKnownTruth(events, truth);
            Check(report.value("verdict", "") == "proved",
                  "u4.6/prov: the real replay matches the known truth",
                  report.dump().substr(0, 260));
            Check(report.value("coverage", 0.0) == 1.0,
                  "u4.6/prov: coverage is complete for this scenario");
            const Json integrity = CheckEventIntegrity(events, "rev-4");
            Check(integrity.value("ok", false),
                  "u4.6/prov: the real events pass the integrity check",
                  integrity.dump().substr(0, 240));
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u2_provcheck_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u2_provcheck_test passed\n");
    return 0;
}
