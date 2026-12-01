// U8.7: negative acceptance.  Each mutation must be refuted with a counterexample or
// conservatively refused; a mutation that slips through is a gap, never a pass.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "graph_edit/u8_negative.h"

using sigflow::graph_edit::Json;
using sigflow::graph_edit::NegativeMutations;
using sigflow::graph_edit::RunNegativeAcceptance;

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& label, const std::string& detail = "") {
    std::printf("%s %s%s%s\n", ok ? "PASS" : "FAIL", label.c_str(),
                detail.empty() ? "" : " :: ", detail.c_str());
    if (!ok) ++g_failures;
}

Json Port(const std::string& id, const std::string& name, const std::string& direction) {
    return {{"id", id}, {"name", name}, {"parent", "d1"}, {"direction", direction},
            {"width", 1}};
}

Json Cell(const std::string& id, const std::string& type) {
    return {{"id", id}, {"name", "$" + type + "$" + id}, {"parent", "d1"},
            {"cell_type", type}};
}

Json Net(const std::string& id, const std::string& name) {
    return {{"id", id}, {"parent", "d1"}, {"name", name}, {"width", 1}};
}

Json Conn(const std::string& owner, const std::string& pin, const std::string& direction,
          const std::string& net) {
    return {{"id", "c_" + owner + "_" + pin}, {"parent", "d1"}, {"owner", owner},
            {"pin", pin}, {"direction", direction}, {"net_ids", Json::array({net})}};
}

// y = a & b (k1), z = a & b (k2).  Both outputs are enumerable.
Json Design() {
    Json graph = {{"schema", "sigflow.sgraph/1"},
                  {"version", "v1"},
                  {"top", "d1"},
                  {"defs", Json::array({{{"id", "d1"}, {"name", "top"},
                                         {"ports", Json::array({"pa", "pb", "py", "pz"})},
                                         {"instances", Json::array()},
                                         {"cells", Json::array({"k1", "k2"})}}})},
                  {"ports", Json::array({Port("pa", "a", "input"),
                                         Port("pb", "b", "input"),
                                         Port("py", "y", "output"),
                                         Port("pz", "z", "output")})},
                  {"instances", Json::array()},
                  {"cells", Json::array({Cell("k1", "$and"), Cell("k2", "$and")})},
                  {"nets", Json::array({Net("n_a", "a"), Net("n_b", "b"),
                                        Net("n_y", "y"), Net("n_z", "z"),
                                        Net("n_my", "my"), Net("n_mz", "mz")})},
                  {"connections", Json::array()}};
    graph["connections"].push_back(Conn("pa", "a", "input", "n_a"));
    graph["connections"].push_back(Conn("pb", "b", "input", "n_b"));
    graph["connections"].push_back(Conn("k1", "A", "input", "n_a"));
    graph["connections"].push_back(Conn("k1", "B", "input", "n_b"));
    graph["connections"].push_back(Conn("k1", "Y", "output", "n_my"));
    graph["connections"].push_back(Conn("k2", "A", "input", "n_a"));
    graph["connections"].push_back(Conn("k2", "B", "input", "n_b"));
    graph["connections"].push_back(Conn("k2", "Y", "output", "n_mz"));
    graph["connections"].push_back(Conn("py", "y", "output", "n_my"));
    graph["connections"].push_back(Conn("pz", "z", "output", "n_mz"));
    return graph;
}

Json Options() {
    Json options = Json::object();
    options["outputs"] = Json::array({"y", "z"});
    return options;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    try {
        // (a) the mutation families are declared with their coverage needs.
        {
            const Json families = NegativeMutations();
            Check(families.value("ok", false), "u8.7/negative: the families are listed",
                  families.dump().substr(0, 160));
            Check(families["counts"].value("mutations", 0) == 10,
                  "u8.7/negative: ten families are covered",
                  families["counts"].dump());
            bool has_memory = false, has_sequential = false;
            for (const auto& item : families["mutations"]) {
                if (item.value("id", "") == "address_conflict") has_memory = true;
                if (item.value("id", "") == "late_difference") has_sequential = true;
            }
            Check(has_memory && has_sequential,
                  "u8.7/negative: the memory and sequential families are named");
        }
        // (b) the control passes: the reference design does not refute itself.
        {
            const Json run = RunNegativeAcceptance(Design(), Options());
            Check(run.value("ok", false), "u8.7/negative: the harness runs",
                  run.dump().substr(0, 240));
            bool control_clean = false;
            for (const auto& item : run["results"]) {
                if (item.value("id", "") == "control" &&
                    item.value("outcome", "") == "clean") {
                    control_clean = true;
                }
            }
            Check(control_clean, "u8.7/negative: the control is clean");
        }
        // (c) the enumerable mutations are refuted, each with a counterexample.
        {
            const Json run = RunNegativeAcceptance(Design(), Options());
            int refuted = 0;
            int with_witness = 0;
            for (const auto& item : run["results"]) {
                if (item.value("outcome", "") != "refuted") continue;
                ++refuted;
                if (item.contains("counterexample")) ++with_witness;
            }
            Check(refuted >= 3, "u8.7/negative: the enumerable mutations are refuted",
                  std::to_string(refuted));
            Check(with_witness == refuted,
                  "u8.7/negative: every refutation carries a counterexample",
                  std::to_string(with_witness) + "/" + std::to_string(refuted));
            // The counterexample is a concrete assignment, not "it differs somewhere".
            for (const auto& item : run["results"]) {
                if (item.value("outcome", "") != "refuted") continue;
                Check(item["counterexample"].contains("assignment") &&
                          item["counterexample"].contains("expected") &&
                          item["counterexample"].contains("actual"),
                      "u8.7/negative: the witness names the assignment and both values",
                      item["counterexample"].dump().substr(0, 160));
                break;
            }
        }
        // (d) the uncovered families are refused, not silently passed.
        {
            const Json run = RunNegativeAcceptance(Design(), Options());
            int unsupported = 0;
            for (const auto& item : run["results"]) {
                if (item.value("outcome", "") == "unsupported") ++unsupported;
            }
            Check(unsupported >= 5,
                  "u8.7/negative: the families outside the model are refused",
                  std::to_string(unsupported));
            for (const auto& item : run["results"]) {
                if (item.value("outcome", "") != "unsupported") continue;
                Check(!item.value("reason", "").empty(),
                      "u8.7/negative: a refusal says why it cannot check",
                      item.value("reason", ""));
                break;
            }
        }
        // (e) nothing is ever reported as Proved.
        {
            const Json run = RunNegativeAcceptance(Design(), Options());
            Check(run.value("never_proved", false),
                  "u8.7/negative: the harness declares that no mutation is proved");
            bool any_proved = false;
            for (const auto& item : run["results"]) {
                if (item.value("outcome", "") == "proved") any_proved = true;
            }
            Check(!any_proved, "u8.7/negative: no mutation is reported as Proved");
            Check(run["counts"].value("not_detected", -1) == 0,
                  "u8.7/negative: no mutation slipped through",
                  run["counts"].dump());
        }
        // (f) a design that cannot be enumerated fails the harness loudly.
        {
            Json broken = Design();
            broken["cells"][0]["cell_type"] = "$mul";     // not in the enumerable subset
            const Json run = RunNegativeAcceptance(broken, Options());
            Check(!run.value("ok", true) || !run.contains("results") ||
                      run["results"].size() <= 1,
                  "u8.7/negative: an unenumerable design does not yield a clean harness",
                  run.dump().substr(0, 200));
        }
        // (g) a non-graph is refused.
        {
            Check(!RunNegativeAcceptance(Json::object(), Options()).value("ok", true),
                  "u8.7/negative: a document that is not a graph is refused");
        }
        // (h) the run is deterministic.
        {
            const Json a = RunNegativeAcceptance(Design(), Options());
            const Json b = RunNegativeAcceptance(Design(), Options());
            Check(a.dump() == b.dump(), "u8.7/negative: two runs agree");
        }
    } catch (const std::exception& error) {
        std::printf("EXCEPTION %s\n", error.what());
        return 2;
    }
    if (g_failures != 0) {
        std::printf("SUMMARY u8_negative_test failed: %d\n", g_failures);
        return 1;
    }
    std::printf("SUMMARY u8_negative_test passed\n");
    return 0;
}
